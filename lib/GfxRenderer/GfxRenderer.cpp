#include "GfxRenderer.h"

#include <BidiUtils.h>
#include <BuildScratch.h>
#include <FontDecompressor.h>
#include <HalGPIO.h>
#include <Logging.h>
#include <SdCardFont.h>
#include <Utf8.h>
#include <BoardConfig.h>  // [e39p1 去重影 2026-08-03] BoardConfig::isE39P1() 门控局部 GC 行为
#include <esp_task_wdt.h>  // esp_task_wdt_status/reset —— BMP 解码重循环中喂 TWDT(见下方 feedWatchdogIfSubscribed)
#include <esp_heap_caps.h>  // [2026-12-01 方案B] heap_caps_get_largest_free_block —— 截断缓存写入前的堆闸门
#include <mutex>            // [2026-12-01 方案B] std::mutex —— 截断缓存跨任务互斥(渲染任务/测量路径)
#include <new>              // [2026-12-01 方案B] std::nothrow —— 截断缓存懒分配失败不抛异常
#include <builtinFonts/fontIds.h>  // [2026-10-28 两级整串择优] NOTOSANSSC_UI_14_FONT_ID —— resolveTextFontId 的 flash 候选①。lib 层不得 include src/fontIds.h(库隔离), 引库内 builtinFonts 版(与 builtinFonts/all.h 同式)。
#include "BitmapHelpers.h"  // quantize1bitWide —— 2-bit 灰阶 BMP 还原成 B/W 网点的全范围噪声抖动

#include <algorithm>

#include "FontCacheManager.h"

namespace {

/**
 * 【作用】喂任务看门狗(TWDT)，但仅在当前任务【已订阅】TWDT 时才喂（未订阅时 reset 会返回
 *        ESP_ERR_NOT_FOUND，故先 esp_task_wdt_status(nullptr) 探测）。
 *
 * 【为什么不复用 src/util/TaskWatchdog.h】本项目 lib/ 是独立库层，PlatformIO 不会把 src/ 加入
 *   库的 include 路径，lib 反向 include src 的头文件会编译失败（实测 lib/ 下无任何文件依赖 src/util/）。
 *   故此处直接调 ESP-IDF 原生 API，语义与 src/util/TaskWatchdog.h 的
 *   resetTaskWatchdogIfSubscribed() 完全一致。
 *
 * 【为什么必须喂】BMP 解码（drawBitmap / drawBitmap1Bit）是"逐行 SD 读取 + 逐像素 Atkinson 抖动"
 *   的双重循环，循环趟数 = 源图【全高 × 全宽】——缩放只改变落点坐标，不减少循环次数。
 *   一张 2048×1536 的图要跑约 314 万次内层迭代，从 loopTask 同步调用时远超 TWDT 超时
 *   （sdkconfig: CONFIG_ESP_TASK_WDT_TIMEOUT_S=5）→ panic reboot。
 *   【实测】2026-08-31 打开/渲染 BMP 时 loopTask 被饿死约 6.3s 触发 TWDT 复位。
 */
inline void feedWatchdogIfSubscribed() {
  if (esp_task_wdt_status(nullptr) == ESP_OK) {
    esp_task_wdt_reset();
  }
}

/**
 * Resolves the requested style to the best available style in the given SD card font.
 * Falls back gracefully when the font lacks the requested variant.
 */
uint8_t resolveSdCardStyle(const SdCardFont& font, const EpdFontFamily::Style style) {
  return font.resolveStyle(static_cast<uint8_t>(style));
}
}  // namespace

namespace {
const char* resolveVisualText(const char* text, std::string& visualBuffer, BidiUtils::BidiBaseDir baseDir);

// Appends the shaped visual form of every RTL token in `text` to `shapedOut`.
// getTextAdvanceX() measures the bidi-reordered, Arabic-shaped codepoint stream,
// so the SD advance table must be warmed with the presentation forms as well as
// the logical codepoints — otherwise every RTL word measurement misses the fast
// path and falls through to onGlyphMiss(), which opens the .cpfont and reads
// glyph metadata + bitmap into the 8-slot overflow ring, once per glyph.
// Tokens without RTL lead bytes (0xD6-0xDB) are skipped with a byte scan, so
// pure-LTR text pays almost nothing.
void appendShapedRtlTokens(const char* text, std::string& shapedOut) {
  const auto isBreak = [](const char c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t'; };
  std::string token;
  std::string visual;
  const char* p = text;
  while (*p) {
    while (*p && isBreak(*p)) ++p;
    const char* start = p;
    bool hasRtlBytes = false;
    while (*p && !isBreak(*p)) {
      const auto b = static_cast<unsigned char>(*p);
      hasRtlBytes = hasRtlBytes || (b >= 0xD6 && b <= 0xDB);
      ++p;
    }
    if (!hasRtlBytes) continue;
    token.assign(start, p - start);
    if (BidiUtils::applyBidiVisual(token.c_str(), visual, static_cast<int>(BidiUtils::BidiBaseDir::AUTO))) {
      shapedOut += visual;
    }
  }
}
}  // namespace

const uint8_t* GfxRenderer::getGlyphBitmap(const EpdFontData* fontData, const EpdGlyph* glyph) const {
  if (fontData->groups != nullptr) {
    auto* fd = fontCacheManager_ ? fontCacheManager_->getDecompressor() : nullptr;
    if (!fd) {
      LOG_ERR("GFX", "Compressed font but no FontDecompressor set");
      return nullptr;
    }
    uint32_t glyphIndex = static_cast<uint32_t>(glyph - fontData->glyph);
    // For page-buffer hits the pointer is stable for the page lifetime.
    // For hot-group hits it is valid only until the next getBitmap() call — callers
    // must consume it (draw the glyph) before requesting another bitmap.
    return fd->getBitmap(fontData, glyph, glyphIndex);
  }
  // For SD card fonts, check if the glyph was loaded on demand into the overflow
  // buffer.  getOverflowBitmap() returns:
  //   - bitmap pointer for overflow glyphs with bitmap data
  //   - nullptr for overflow glyphs without bitmap data (e.g. space: width=0, height=0)
  //   - nullptr for non-overflow glyphs (normal prewarmed path)
  // We distinguish overflow-with-no-bitmap from non-overflow by checking isOverflowGlyph().
  if (fontData->glyphMissCtx) {
    auto* sdFont = SdCardFont::fromMissCtx(fontData->glyphMissCtx);
    if (sdFont->isOverflowGlyph(glyph)) {
      return sdFont->getOverflowBitmap(glyph);  // may be nullptr for zero-width glyphs
    }
  }
  return &fontData->bitmap[glyph->dataOffset];
}

void GfxRenderer::ensureSdCardFontReady(int fontId, const char* utf8Text, uint8_t styleMask) const {
  auto it = sdCardFonts_.find(fontId);
  if (it != sdCardFonts_.end()) {
    std::string shaped;
    appendShapedRtlTokens(utf8Text, shaped);
    int missed = it->second->buildAdvanceTable(utf8Text, styleMask, shaped.empty() ? nullptr : shaped.c_str());
    if (missed > 0) {
      LOG_DBG("GFX", "ensureSdCardFontReady: %d glyph(s) not found", missed);
    }
  }
}

void GfxRenderer::ensureSdCardFontReady(int fontId, const std::vector<std::string>& words, bool includeHyphen,
                                        uint8_t styleMask) const {
  auto it = sdCardFonts_.find(fontId);
  if (it != sdCardFonts_.end()) {
    // Augment the persistent advance-only table for layout measurement.
    // The table survives across paragraphs/sections (capped per font), so
    // repeated indexing of the same SD font amortizes glyph-metric SD reads.
    std::string shaped;
    for (const auto& w : words) {
      appendShapedRtlTokens(w.c_str(), shaped);
    }
    int missed =
        it->second->buildAdvanceTable(words, includeHyphen, styleMask, shaped.empty() ? nullptr : shaped.c_str());
    if (missed > 0) {
      LOG_DBG("GFX", "ensureSdCardFontReady: %d glyph(s) not found", missed);
    }
  }
}

// 作用: 对 primaryFontId 的 fallback 字体(通常是 SD 卡字体)做完整 prewarm, 把 utf8Text 中
//       所有字形一次性载入 mini 缓存。用于 UI 屏在绘制前预取长中文文本, 避免逐字 onGlyphMiss。
// 【入参】primaryFontId —— UI 字号 ID(如 UI_12_FONT_ID); 函数内部查 fallbackFontMap_ 取得真正的
//                          fallback 字体 ID 并 prewarm 它。
//         utf8Text —— 要绘制的 UTF-8 文本(可包含 ASCII/数字, fallback 字体通常也含这些字形)。
//         styleMask —— 要预热的风格位掩码(默认 bit0=REGULAR)。
// 【返回值】无。
void GfxRenderer::prewarmFallbackFont(int primaryFontId, const char* utf8Text, uint8_t styleMask) const {
  if (!fontCacheManager_ || !utf8Text || utf8Text[0] == '\0') return;
  auto fbIt = fallbackFontMap_.find(primaryFontId);
  if (fbIt == fallbackFontMap_.end()) return;  // 无 fallback, nothing to prewarm
  fontCacheManager_->prewarmCache(fbIt->second, utf8Text, styleMask);
}

void GfxRenderer::releaseSdCardFontCaches(bool forceReapTombstones) {
  // 遍历所有已注册 SD 字体, 退出阅读器时释放其渲染缓存, 不常驻内存。
  for (auto& kv : sdCardFonts_) {
    if (kv.second) kv.second->releaseRenderCache();
  }
  // [2026-11-03 Fix A] 退出路径强制收割墓碑: releaseRenderCache 经 deferredFreeFontBlock 把
  //   字形/advance 缓存推入墓碑环(freedAtMs=now), 普通收割(reapTombstonesNow)要等 2s 宽限期;
  //   而退出后落在内置 UI 屏(最近阅读/主页)不再触碰 SD 字体 → 无人触发 reap → ~29KB 浮亏在环里
  //   把堆切碎(largest 30.9KB→8.4KB 实证)。forceReapTombstones=true 时绕过宽限期立即物理释放。
  //   安全性由调用方保证: 仅 ActivityManager::exitActivity() 持有的 RenderLock 期间调用才传 true
  //   (渲染任务被挡在锁外, 无 UAF 窗口); 非退出路径(如 EPUB tryRestorePrevFb)传 false 或不传。
  if (forceReapTombstones) {
    SdCardFont::reapTombstonesForce();
  }
}

// [2026-12-01 字形预取·按页生命周期] 任一已注册 SD 字体的 mini 位图区是否在位(见 GfxRenderer.h 注释)
bool GfxRenderer::sdFontRenderCachePresent() const {
  for (auto& kv : sdCardFonts_) {
    if (kv.second && kv.second->hasRenderCache()) return true;
  }
  return false;
}

void GfxRenderer::begin() {
  frameBuffer = display.getFrameBuffer();
  if (!frameBuffer) {
    LOG_ERR("GFX", "!! No framebuffer");
    assert(false);
  }
  panelWidth = display.getDisplayWidth();
  panelHeight = display.getDisplayHeight();
  panelWidthBytes = display.getDisplayWidthBytes();
  frameBufferSize = display.getBufferSize();
  bwBufferChunks.assign((frameBufferSize + BW_BUFFER_CHUNK_SIZE - 1) / BW_BUFFER_CHUNK_SIZE, nullptr);
}

void GfxRenderer::releaseFrameBufferForBuild() {
  // Lend the framebuffer's bytes IN PLACE: the allocation is never freed, so
  // it cannot move and repeated loans cannot fragment the heap (the previous
  // free+realloc model measurably decayed the max contiguous block over a
  // session). The bytes are deposited in the build-scratch registry so
  // memory-hungry build phases (e.g. InflateStream's tinfl state + window)
  // can claim them instead of allocating.
  uint32_t size = 0;
  uint8_t* scratch = display.lendFrameBufferStorage(&size);
  frameBuffer = nullptr;
  if (scratch) {
    buildscratch::lend(scratch, size);
  }
}

bool GfxRenderer::restoreFrameBufferAfterBuild() {
  buildscratch::reclaim();
  display.returnFrameBufferStorage();  // cannot fail: the allocation was never freed
  frameBuffer = display.getFrameBuffer();
  return frameBuffer != nullptr;
}

GfxRenderer::FrameBufferLoan::FrameBufferLoan(GfxRenderer& renderer) : renderer_(renderer) {
  // Nesting guard: if the framebuffer is already lent out (an outer loan),
  // stay inert so this end() cannot return storage the outer loan still owns.
  if (!renderer_.hasFrameBuffer()) return;
  renderer_.releaseFrameBufferForBuild();
  active_ = true;
}

void GfxRenderer::FrameBufferLoan::end() {
  if (!active_) return;
  active_ = false;
  if (!renderer_.restoreFrameBufferAfterBuild()) {
    // Only reachable if the framebuffer never existed, which begin() already
    // asserts against; kept as a backstop since running blind helps nobody.
    LOG_ERR("GFX", "Framebuffer restore failed - restarting");
    ESP.restart();
  }
}

bool GfxRenderer::isFontCacheScanning() const { return fontCacheManager_ && fontCacheManager_->isScanning(); }

void GfxRenderer::insertFont(const int fontId, EpdFontFamily font) {
  auto result = fontMap.insert({fontId, font});
  if (!result.second) {
    LOG_ERR("GFX", "Font ID %d already registered, ignoring duplicate", fontId);
  }
  truncCacheEpoch_++;  // [2026-12-01 方案B] 字体表变更 → 截断缓存整批作废
}

// [2026-11-11 空闲全卸载] 整串 CJK 覆盖检查(resolveTextFontId 候选① 与
// tryResolveSdFallbackFont 候选② 共用): 逐码点扫描 text, 全部 CJK 码点都能被 fam
// 提供字形 → true。非 CJK 码点(ASCII/数字/标点)不参与判定(由 per-glyph 字体回退兜住)。
#ifdef CROSSPOINT_CJK_FLASH_FONT
static bool cjkStringFullyCovered(const char* text, const EpdFontFamily::Style style, const EpdFontFamily& fam) {
  const char* cursor = text;
  uint32_t cp;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&cursor)))) {
    if (utf8IsCjkCodepoint(cp) && !fam.hasCodepoint(cp, style)) return false;
  }
  return true;
}
#endif

// [2026-11-21] 单码点覆盖检测(公开 API, 见 GfxRenderer.h 注释): 仅内存区间二分,
//   不触发 SD 加载/回退/惰性重载钩子。fontId 未注册返回 false。
bool GfxRenderer::fontHasCodepoint(const int fontId, const uint32_t cp, const EpdFontFamily::Style style) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) return false;
  return fontIt->second.hasCodepoint(cp, style);
}

// [2026-11-23 UI 跟随激活字体] 候选优先级重排(用户拍板: 激活新字体后 UI 文案也要换):
//   ②' SD fallback 已注册(setupUiFallbacks 注册的用户激活 SD 字体)且整串全覆盖 → 走 SD。
//      只接受全覆盖: SD 盖不住的串落 flash 候选①, UI 不豆腐。
//   ①' flash 烘焙 CJK 字体: SD 未注册/未加载/盖不住时的兜底(SD 间歇失败 UI 仍安全)。
//      SD 未加载时 fallbackFontMap_ 里是开机 main.cpp 注册的 flash CJK 条目(同为 flash),
//      行为与旧 flash-first 等价; SD 被空闲卸载(unloadAll 清表)时同样落①', 不 tofu。
//   ②  候选②求值器 + 惰性重载钩子(原兜底语义原样保留: 结构性缺失触发一次重载)。
//   RAM 代价为零: setupUiFallbacks 本就常驻 14/16pt SD 字体供动态内容回退, 固定 UI 文案
//   复用同一批字体实例, 仅字形缓存命中率上升, 不新增任何区间表/kern 表。
int GfxRenderer::resolveTextFontId(const int fontId, const char* text, const EpdFontFamily::Style style) const {
  if (text == nullptr || *text == '\0') {
    return fontId;
  }

  // [2026-10-28 两级整串择优] 决策粒度 = 整串, 绝不 per-glyph 混字体:
  //   drawText 的逐字推进宽度取"实际提供字形者"的 advanceX(见 drawText 内 glyph->advanceX),
  //   若一串里混 SD(16pt)与 flash(14pt)字形, advance 口径不一致会逐字累积错位
  //   (2026-10-28 方案A 实证: "像素1偏到345")。故改为两级候选【整串】评估。
  //   [2026-11-23 优先级重排] 原为 flash 候选①恒优先(SD 失败 UI 不 tofu), 代价是激活新
  //   字体后固定 UI 文案永远内置字体; 现改为"SD fallback 全覆盖优先、flash 兜底"(详见下方
  //   候选②'块与函数头注释), tofu 安全性由"只接受整串全覆盖 + flash 全覆盖兜底"保住。
  //   lib 层不得 include src/fontIds.h(库隔离), 故引库内 builtinFonts/fontIds.h(与 all.h 同式)。
  //   性能: hasCodepoint 是内存区间二分, 每串两遍扫描微秒级; primary 全覆盖快路径保证
  //   正文(SD 字体直画)零额外负担。

  // 快路径 + 主扫描: 找出 primary 缺的第一个 CJK 码点(其余 CJK 是否全有没有关系, 择优以
  // "全覆盖"为准, 兜底只看第一个缺字)。
  bool hasCjk = false;
  uint32_t primaryMissingCp = 0;  // primary 缺的第一个 CJK; 0 = 全覆盖(或串内无 CJK)
  {
    const auto fontIt = fontMap.find(fontId);
    if (fontIt == fontMap.end()) {
      return fontId;  // unknown primary — let the caller handle it
    }
    const char* cursor = text;
    uint32_t cp;
    while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&cursor)))) {
      if (!utf8IsCjkCodepoint(cp)) continue;
      hasCjk = true;
      if (!fontIt->second.hasCodepoint(cp, style)) {
        primaryMissingCp = cp;
        break;
      }
    }
  }
  if (!hasCjk || primaryMissingCp == 0) {
    return fontId;  // 纯拉丁串 / primary 全覆盖: 原样(正文 SD 直画的零开销路径)
  }

  // [2026-11-23 UI 跟随激活字体] 候选②' 先行: SD fallback 已注册且整串全覆盖 → 整串走 SD。
  //   注意此处不复用惰性重载钩子: SD 被卸载时表里没有条目(hasRegisteredSdFallback=false),
  //   落到下方 flash 候选①' 兜底即可 —— 钩子重载留给动态内容(书名等)触发, UI 文案不背
  //   "每帧触发 100-300ms SD 重载"的锅。
  if (hasRegisteredSdFallback(fontId)) {
    const int sdFull = tryResolveSdFallbackFont(fontId, text, style, primaryMissingCp,
                                                /*requireFullCoverage=*/true);
    if (sdFull != 0) return sdFull;
  }

// [2026-11-17 preview-only 例外] 仅 [env:e39p1_preview] 定义 E39P1_PREVIEW_CJK_12:
//   跳过 flash 候选①, 让固定 UI 文案也走候选②(setupUiFallbacks 注册的 SD 12pt);
//   SD 12pt 未加载/无卡时候选②仍是开机注册的 flash 14pt, 不会 tofu。
//   其它 env 没有这个宏, 本分支与改动前完全一致。
#if defined(CROSSPOINT_CJK_FLASH_FONT) && !defined(E39P1_PREVIEW_CJK_12)
  // 候选①': flash 烘焙字整串全覆盖 → 整串走 flash(SD 未注册/盖不住时的 UI 安全兜底,
  //   零 SD 访问)。[2026-11-11 空闲全卸载] 覆盖检查抽成文件级 cjkStringFullyCovered。
  {
    const auto flashIt = fontMap.find(NOTOSANSSC_UI_14_FONT_ID);
    if (flashIt != fontMap.end() && flashIt->first != fontId &&
        cjkStringFullyCovered(text, style, flashIt->second)) {
      return NOTOSANSSC_UI_14_FONT_ID;
    }
  }
#endif

  // 候选② + 兜底: fallbackFontMap_[fontId](SD / 无 SD 时 flash)。
  // [2026-11-11 空闲全卸载] 求值器抽出为 tryResolveSdFallbackFont; 结构性缺失(SD 字体被
  //   unloadForIdle 卸载 → 表里没有该项)时触发 cjkFallbackMissHook_ 惰性重载一次再重试
  //   —— 覆盖"退出阅读器弹栈回旧界面(onEnter 不重跑)"场景的中文书名/文件名渲染。
  //   只对结构性缺失触发(hasRegisteredSdFallback==false): 覆盖性 miss(fallback 在但
  //   生僻字盖不住)重载无济于事, 保持旧行为不空转。首帧重载开销 ~100-300ms(SD 读区间
  //   表+kern 类表), 之后 fallback 已注册 → 后续帧零钩子零开销。
  int resolved = tryResolveSdFallbackFont(fontId, text, style, primaryMissingCp);
  if (resolved == 0 && cjkFallbackMissHook_ != nullptr && !hasRegisteredSdFallback(fontId)) {
    cjkFallbackMissHook_();
    resolved = tryResolveSdFallbackFont(fontId, text, style, primaryMissingCp);
  }
  if (resolved != 0) return resolved;
  return fontId;
}

// [2026-11-11 空闲全卸载] 候选②求值器实现(语义 = 原 resolveTextFontId 的候选②块原样搬移,
//   仅把"最终落到 primary"的出口改为返回 0 哨兵, 便于调用方区分"命中"与"未命中")。
int GfxRenderer::tryResolveSdFallbackFont(const int fontId, const char* text, const EpdFontFamily::Style style,
                                          const uint32_t primaryMissingCp, const bool requireFullCoverage) const {
  if (!fallbackFontMap_.empty()) {
    const auto fbIt = fallbackFontMap_.find(fontId);
    if (fbIt != fallbackFontMap_.end()) {
      const int fallbackFontId = fbIt->second;
      const auto fallbackIt = fontMap.find(fallbackFontId);
      if (fallbackIt != fontMap.end()) {
        const EpdFontFamily& fallback = fallbackIt->second;
#ifdef CROSSPOINT_CJK_FLASH_FONT
        if (cjkStringFullyCovered(text, style, fallback)) {
          return fallbackFontId;  // ② 动态内容: SD 整串接管, 字全
        }
        // 兜底: 两级都盖不全(生僻字) → fallback 至少能补第一个缺字才切(缺字给 U+FFFD/方块)。
        // [2026-11-23 UI 跟随激活字体] requireFullCoverage=true 时跳过此兜底:
        //   SD 优先于 flash 候选① 的场景只接受整串全覆盖, 盖不住 → 返回 0 落 flash 兜底。
        if (!requireFullCoverage && fallback.hasCodepoint(primaryMissingCp, style)) {
          return fallbackFontId;
        }
#else
        // 无 flash 烘焙字体构建: 保持旧语义 —— fallback 能补第一个缺字即整串切。
        if (fallback.hasCodepoint(primaryMissingCp, style)) {
          return fallbackFontId;
        }
#endif
      }
    }
  }
  return 0;  // 未命中(表空 / 无 fontId 项 / 字体未注册 / 盖不住且补不了第一个缺字)
}

// Translate logical (x,y) coordinates to physical panel coordinates based on current orientation
// This should always be inlined for better performance
static inline void rotateCoordinates(const GfxRenderer::Orientation orientation, const int x, const int y, int* phyX,
                                     int* phyY, const uint16_t panelWidth, const uint16_t panelHeight) {
  switch (orientation) {
    case GfxRenderer::Portrait: {
      // Logical portrait (480x800) → panel (800x480)
      // Rotation: 90 degrees clockwise
      *phyX = y;
      *phyY = panelHeight - 1 - x;
      break;
    }
    case GfxRenderer::LandscapeClockwise: {
      // Logical landscape (800x480) rotated 180 degrees (swap top/bottom and left/right)
      *phyX = panelWidth - 1 - x;
      *phyY = panelHeight - 1 - y;
      break;
    }
    case GfxRenderer::PortraitInverted: {
      // Logical portrait (480x800) → panel (800x480)
      // Rotation: 90 degrees counter-clockwise
      *phyX = panelWidth - 1 - y;
      *phyY = x;
      break;
    }
    case GfxRenderer::LandscapeCounterClockwise: {
      // Logical landscape (800x480) aligned with panel orientation
      *phyX = x;
      *phyY = y;
      break;
    }
  }
}

// Output of screenRectToAlignedMemRect: a rectangle in panel-memory
// coordinates whose x and width are guaranteed to be multiples of 8 (the
// SDK's EInkDisplay::displayWindow alignment requirement). `valid == false`
// means the input was empty or fully outside the panel.
struct AlignedMemRect {
  uint16_t x = 0;
  uint16_t y = 0;
  uint16_t w = 0;
  uint16_t h = 0;
  bool valid = false;
};

// Translate a screen-coordinate rectangle (the coordinate system used by
// fillRect / drawText / the rest of the renderer's public API) into a
// panel-memory rectangle suitable for direct framebuffer indexing. Rotates
// the rectangle's two opposite corners with rotateCoordinates(), takes the
// bounding box (which naturally swaps width/height in Portrait /
// PortraitInverted), then snaps the x extent outward to multiples of 8 and
// clamps to panel bounds. Precondition: panel dims are multiples of 8 (true
// for the 800x480 panel), so clamping cannot re-break alignment.
static AlignedMemRect screenRectToAlignedMemRect(GfxRenderer::Orientation orientation, int sx, int sy, int sw, int sh,
                                                 uint16_t panelWidth, uint16_t panelHeight) {
  AlignedMemRect out;
  if (sw <= 0 || sh <= 0) return out;

  int x0, y0, x1, y1;
  rotateCoordinates(orientation, sx, sy, &x0, &y0, panelWidth, panelHeight);
  rotateCoordinates(orientation, sx + sw - 1, sy + sh - 1, &x1, &y1, panelWidth, panelHeight);

  const int memXLo = std::min(x0, x1);
  const int memYLo = std::min(y0, y1);
  const int memXHi = std::max(x0, x1) + 1;  // exclusive upper bound
  const int memYHi = std::max(y0, y1) + 1;

  // Snap x outward to multiples of 8.
  int alignedXLo = memXLo & ~0x7;        // round down
  int alignedXHi = (memXHi + 7) & ~0x7;  // round up

  if (alignedXLo < 0) alignedXLo = 0;
  if (alignedXHi > panelWidth) alignedXHi = panelWidth;
  int clampedYLo = memYLo;
  int clampedYHi = memYHi;
  if (clampedYLo < 0) clampedYLo = 0;
  if (clampedYHi > panelHeight) clampedYHi = panelHeight;

  if (alignedXHi <= alignedXLo || clampedYHi <= clampedYLo) return out;

  out.x = static_cast<uint16_t>(alignedXLo);
  out.y = static_cast<uint16_t>(clampedYLo);
  out.w = static_cast<uint16_t>(alignedXHi - alignedXLo);
  out.h = static_cast<uint16_t>(clampedYHi - clampedYLo);
  out.valid = true;
  return out;
}

enum class TextRotation { None, Rotated90CW };

// Shared glyph rendering logic for normal and rotated text.
// Coordinate mapping and cursor advance direction are selected at compile time via the template parameter.
// Render a glyph at 50% scale. Used for SUP/SUB style bits.
//
// Each destination pixel represents a 2x2 source block. Drawing when that block
// contains ink preserves thin strokes that nearest-neighbor sampling can skip.
//
// The advance width is also halved in drawText() so layout reserves exactly the right
// horizontal space for the scaled glyph.
static void renderCharScaled(const GfxRenderer& renderer, GfxRenderer::RenderMode renderMode,
                             const EpdFontFamily& fontFamily, const uint32_t cp, int cursorX, int cursorY,
                             const bool pixelState, const EpdFontFamily::Style style) {
  const EpdGlyph* glyph = fontFamily.getGlyph(cp, style);
  if (!glyph) return;

  const EpdFontData* fontData = fontFamily.getData(style);
  const uint8_t* bitmap = renderer.getGlyphBitmap(fontData, glyph);
  if (!bitmap) return;

  const int srcW = glyph->width;
  const int srcH = glyph->height;
  const int dstW = (srcW + 1) / 2;  // ceil so odd-width glyphs aren't clipped
  const int dstH = (srcH + 1) / 2;
  // Scale the glyph bearing by the same factor so the scaled glyph sits at the correct
  // pixel offset from the (already-shifted) cursor position.
  const int baseX = cursorX + glyph->left / 2;
  const int baseY = cursorY - glyph->top / 2;

  if (fontData->is2Bit) {
    // 2-bit packed format: 4 pixels per byte, MSB first, 2 bits per pixel.
    // raw value: 0=white, 1=light-gray, 2=dark-gray, 3=black.
    for (int dstY = 0; dstY < dstH; dstY++) {
      const int srcY = dstY * 2;
      for (int dstX = 0; dstX < dstW; dstX++) {
        const int srcX = dstX * 2;
        uint8_t coverage = 0;
        uint8_t maxRaw = 0;
        for (int sampleY = 0; sampleY < 2 && srcY + sampleY < srcH; sampleY++) {
          for (int sampleX = 0; sampleX < 2 && srcX + sampleX < srcW; sampleX++) {
            const int pos = (srcY + sampleY) * srcW + srcX + sampleX;
            const uint8_t byte = bitmap[pos >> 2];
            const uint8_t raw = (byte >> ((3 - (pos & 3)) * 2)) & 0x3;
            coverage += raw;
            if (raw > maxRaw) maxRaw = raw;
          }
        }
        if (maxRaw >= 2 || coverage >= 2) {
          renderer.drawPixel(baseX + dstX, baseY + dstY, pixelState);
        }
      }
    }
  } else {
    // 1-bit packed format: 8 pixels per byte, MSB first.
    for (int dstY = 0; dstY < dstH; dstY++) {
      const int srcY = dstY * 2;
      for (int dstX = 0; dstX < dstW; dstX++) {
        const int srcX = dstX * 2;
        bool hasInk = false;
        for (int sampleY = 0; sampleY < 2 && srcY + sampleY < srcH; sampleY++) {
          for (int sampleX = 0; sampleX < 2 && srcX + sampleX < srcW; sampleX++) {
            const int pos = (srcY + sampleY) * srcW + srcX + sampleX;
            const uint8_t byte = bitmap[pos >> 3];
            const uint8_t bit = 7 - (pos & 7);
            if ((byte >> bit) & 1) {
              hasInk = true;
            }
          }
        }
        if (hasInk) {
          renderer.drawPixel(baseX + dstX, baseY + dstY, pixelState);
        }
      }
    }
  }
}

template <TextRotation rotation = TextRotation::None>
static void renderCharImpl(const GfxRenderer& renderer, GfxRenderer::RenderMode renderMode,
                           const EpdFontFamily& fontFamily, const uint32_t cp, int cursorX, int cursorY,
                           const bool pixelState, const EpdFontFamily::Style style) {
  // 取字形并记下真正提供字形的 family(主字体缺字时可能是回退字体, 例: 中文串里 ASCII 由拉丁回退字体提供)。
  const EpdFontFamily* glyphProvider = &fontFamily;
  const EpdGlyph* glyph = fontFamily.getGlyph(cp, style, glyphProvider);
  if (!glyph) {
    // 字体缺字且该字体连 0xFFFD 替换字形都没有(如烘焙 CJK 字体只含 778 个汉字, 其余码点经
    // EpdFont::getGlyph 回退 0xFFFD 仍查不到 → 返回 null): 画一个空心方块(tofu)占位,
    // 保证"字符始终可见", 绝不整字跳过变空白。用户要求: 不支持的字用乱码展示, 但不能不显示。
    // 调用方在两个 drawText 循环里对 null glyph 用字体 advanceY 作推进宽度, 故方块之后文字不会被挤压重叠。
    // 注: drawRect/drawLine 与 drawText 同处逻辑坐标, 渲染器内部统一做方向变换, 故此处用逻辑 cursor 即可对齐字格。
    // 方块尺寸用主字体(fontFamily)的度量, 与调用方计算的推进宽度(同样取 font.getData)保持一致。
    const EpdFontData* fb = fontFamily.getData(style);
    if (fb && fb->advanceY > 0) {
      const int cellH = fb->ascender - fb->descender;  // 行盒高(ascender 正, descender 负)
      renderer.drawRect(cursorX, cursorY - fb->ascender, fb->advanceY, cellH, 1, true);
    }
    return;
  }

  // 必须用真正提供字形的 family 的 fontData 取度量/位图: getGlyphBitmap 的位图指针绑定到具体 fontData,
  // 若用主字体的 data 去画回退字体的字形会取错数据。
  const EpdFontData* fontData = glyphProvider->getData(style);
  const bool is2Bit = fontData->is2Bit;
  const uint8_t width = glyph->width;
  const uint8_t height = glyph->height;
  const int left = glyph->left;
  const int top = glyph->top;

  // Tiled-grayscale band culling: if this glyph's physical y-extent is entirely
  // outside the active strip, skip it before the expensive bitmap decode. This
  // is what makes per-band re-rendering cheap. No-op outside strip mode.
  if constexpr (rotation == TextRotation::Rotated90CW) {
    const int ob = cursorX + fontData->ascender - top;
    const int ib = cursorY - left;
    if (!renderer.glyphIntersectsStrip(ob, ib - (width - 1), ob + height - 1, ib)) {
      return;
    }
  } else {
    const int gx0 = cursorX + left;
    const int gy0 = cursorY - top;
    if (!renderer.glyphIntersectsStrip(gx0, gy0, gx0 + width - 1, gy0 + height - 1)) {
      return;
    }
  }

  const uint8_t* bitmap = renderer.getGlyphBitmap(fontData, glyph);

  if (bitmap != nullptr) {
    // For Normal:  outer loop advances screenY, inner loop advances screenX
    // For Rotated: outer loop advances screenX, inner loop advances screenY (in reverse)
    int outerBase, innerBase;
    if constexpr (rotation == TextRotation::Rotated90CW) {
      outerBase = cursorX + fontData->ascender - top;  // screenX = outerBase + glyphY
      innerBase = cursorY - left;                      // screenY = innerBase - glyphX
    } else {
      outerBase = cursorY - top;   // screenY = outerBase + glyphY
      innerBase = cursorX + left;  // screenX = innerBase + glyphX
    }

    if (is2Bit) {
      int pixelPosition = 0;
      for (int glyphY = 0; glyphY < height; glyphY++) {
        const int outerCoord = outerBase + glyphY;
        for (int glyphX = 0; glyphX < width; glyphX++, pixelPosition++) {
          int screenX, screenY;
          if constexpr (rotation == TextRotation::Rotated90CW) {
            screenX = outerCoord;
            screenY = innerBase - glyphX;
          } else {
            screenX = innerBase + glyphX;
            screenY = outerCoord;
          }

          const uint8_t byte = bitmap[pixelPosition >> 2];
          const uint8_t bit_index = (3 - (pixelPosition & 3)) * 2;
          // the direct bit from the font is 0 -> white, 1 -> light gray, 2 -> dark gray, 3 -> black
          // we swap this to better match the way images and screen think about colors:
          // 0 -> black, 1 -> dark grey, 2 -> light grey, 3 -> white
          const uint8_t bmpVal = 3 - ((byte >> bit_index) & 0x3);

          if (renderMode == GfxRenderer::BW && bmpVal < 3) {
            // Black (also paints over the grays in BW mode)
            renderer.drawPixel(screenX, screenY, pixelState);
          } else if (renderMode == GfxRenderer::GRAYSCALE_MSB && (bmpVal == 1 || bmpVal == 2)) {
            // Light gray (also mark the MSB if it's going to be a dark gray too)
            // Dedicated X3 gray LUTs now provide proper 4-level gray on both devices
            // We have to flag pixels in reverse for the gray buffers, as 0 leave alone, 1 update
            renderer.drawPixel(screenX, screenY, false);
          } else if (renderMode == GfxRenderer::GRAYSCALE_LSB && bmpVal == 1) {
            // Dark gray
            renderer.drawPixel(screenX, screenY, false);
          }
        }
      }
    } else {
      int pixelPosition = 0;
      for (int glyphY = 0; glyphY < height; glyphY++) {
        const int outerCoord = outerBase + glyphY;
        for (int glyphX = 0; glyphX < width; glyphX++, pixelPosition++) {
          int screenX, screenY;
          if constexpr (rotation == TextRotation::Rotated90CW) {
            screenX = outerCoord;
            screenY = innerBase - glyphX;
          } else {
            screenX = innerBase + glyphX;
            screenY = outerCoord;
          }

          const uint8_t byte = bitmap[pixelPosition >> 3];
          const uint8_t bit_index = 7 - (pixelPosition & 7);

          if ((byte >> bit_index) & 1) {
            renderer.drawPixel(screenX, screenY, pixelState);
          }
        }
      }
    }
  }
}

// 把单个字形按整数倍 scale 最近邻【放大】绘制: 每个源墨点画成 scale×scale 实心块。
// 与 renderCharScaled(50% 缩小, SUP/SUB 用)互补, 供 drawTextScaledNN 使用 —— 用于字库没有
// 大字号但需要醒目文字的场景(如 TXT 建索引弹窗主标题; 设备内置 CJK 仅 14px 一档)。
// 技术与 LyraTheme 的图标 32px→96px 3× 最近邻放大同款: 1bpp 整数倍放大边缘锐利, e-ink 安全。
// BW 语义与 renderCharImpl 的 BW 分支一致: 1bpp 位=1 有墨; 2bit 字体 raw<3(黑+两级灰)都画黑。
// 【入参】cursorX/cursorY — 与 renderCharImpl 同口径的逻辑坐标(文字顶边+ascender 已由调用方加);
//         scale — 整数放大倍数(>=2, ==1 时调用方应直接走 renderCharImpl/drawText)。
// 【返回值】无。
static void renderCharUpscaled(const GfxRenderer& renderer, const EpdFontFamily& fontFamily,
                               const uint32_t cp, const int cursorX, const int cursorY,
                               const bool pixelState, const EpdFontFamily::Style style, const int scale) {
  // 用带回退的 getGlyph: 中文串里 ASCII/数字会落到回退拉丁字体, 位图/度量都取真正提供字形的 family。
  const EpdFontFamily* glyphProvider = &fontFamily;
  const EpdGlyph* glyph = fontFamily.getGlyph(cp, style, glyphProvider);
  if (!glyph) {
    // 缺字: 画放大版 tofu 空心方块占位(宽 = 字体 advanceY×scale, 与 renderCharImpl 同口径),
    // 保证"字符始终可见", 绝不整字跳过变空白。
    const EpdFontData* fb = fontFamily.getData(style);
    if (fb && fb->advanceY > 0) {
      const int cellH = fb->ascender - fb->descender;  // 行盒高(ascender 正, descender 负)
      renderer.drawRect(cursorX, cursorY - fb->ascender * scale, fb->advanceY * scale, cellH * scale, scale, true);
    }
    return;
  }

  // 位图指针绑定到真正提供字形的 family 的 fontData(与 renderCharImpl 同一注意点, 否则取错数据)。
  const EpdFontData* fontData = glyphProvider->getData(style);
  const uint8_t* bitmap = renderer.getGlyphBitmap(fontData, glyph);
  if (!bitmap) return;

  const uint8_t width = glyph->width;
  const uint8_t height = glyph->height;
  // 字形 bearing(left/top) 同步放大, 保证放大后的字形仍落在正确位置。
  const int gx0 = cursorX + glyph->left * scale;
  const int gy0 = cursorY - glyph->top * scale;

  if (fontData->is2Bit) {
    // 2bit 打包(4 像素/字节): raw 0=白 1=浅灰 2=深灰 3=黑; BW 模式下黑+两级灰都画黑。
    int pixelPosition = 0;
    for (int glyphY = 0; glyphY < height; glyphY++) {
      for (int glyphX = 0; glyphX < width; glyphX++, pixelPosition++) {
        const uint8_t byte = bitmap[pixelPosition >> 2];
        const uint8_t bit_index = (3 - (pixelPosition & 3)) * 2;
        const uint8_t bmpVal = 3 - ((byte >> bit_index) & 0x3);
        if (bmpVal < 3) {
          renderer.fillRect(gx0 + glyphX * scale, gy0 + glyphY * scale, scale, scale, pixelState);
        }
      }
    }
  } else {
    // 1bit 打包(8 像素/字节, MSB first): 位=1 有墨。
    int pixelPosition = 0;
    for (int glyphY = 0; glyphY < height; glyphY++) {
      for (int glyphX = 0; glyphX < width; glyphX++, pixelPosition++) {
        const uint8_t byte = bitmap[pixelPosition >> 3];
        if ((byte >> (7 - (pixelPosition & 7))) & 1) {
          renderer.fillRect(gx0 + glyphX * scale, gy0 + glyphY * scale, scale, scale, pixelState);
        }
      }
    }
  }
}

// IMPORTANT: This function is in critical rendering path and is called for every pixel. Please keep it as simple and
// efficient as possible.
void GfxRenderer::drawPixel(const int x, const int y, const bool state) const {
  int phyX = 0;
  int phyY = 0;

  // Note: this call should be inlined for better performance
  rotateCoordinates(orientation, x, y, &phyX, &phyY, panelWidth, panelHeight);

  // Bounds checking against runtime panel dimensions
  if (phyX < 0 || phyX >= panelWidth || phyY < 0 || phyY >= panelHeight) {
    return;  // 越界像素静默丢弃: 不绘制、不刷屏 (原 [TMP-DIAG 2026-08-29] 诊断已确认根因为 WEB Note 单行越界, 已修复)
  }

  // Tiled grayscale: redirect writes to the strip scratch and clip to the
  // current band. Single predictable branch on the hot per-pixel path.
  uint8_t* target = frameBuffer;
  uint32_t rowY = static_cast<uint32_t>(phyY);
  if (_stripActive) {
    if (phyY < _stripY0 || phyY >= _stripY0 + _stripRows) {
      return;  // pixel outside the band currently being rendered
    }
    target = _stripBuf;
    rowY = static_cast<uint32_t>(phyY - _stripY0);
  }

  // Calculate byte position and bit position
  const uint32_t byteIndex = rowY * panelWidthBytes + (phyX / 8);
  const uint8_t bitPosition = 7 - (phyX % 8);  // MSB first

  if (state) {
    target[byteIndex] &= ~(1 << bitPosition);  // Clear bit
  } else {
    target[byteIndex] |= 1 << bitPosition;  // Set bit
  }
}

int GfxRenderer::getTextWidth(const int fontId, const char* text, const EpdFontFamily::Style style,
                              const BidiUtils::BidiBaseDir baseDir) const {
  if (text == nullptr || *text == '\0') {
    return 0;
  }

  // Measure with the same font drawText would render with (see resolveTextFontId)
  // so wrapping, truncation and centering of CJK strings stay consistent.
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return 0;
  }

  std::string visual;
  const char* renderedText = resolveVisualText(text, visual, baseDir);

  int w = 0, h = 0;
  fontIt->second.getTextDimensions(renderedText, &w, &h, style);
  return w;
}

void GfxRenderer::drawCenteredText(const int fontId, const int y, const char* text, const bool black,
                                   const EpdFontFamily::Style style, const BidiUtils::BidiBaseDir baseDir) const {
  const int x = (getScreenWidth() - getTextWidth(fontId, text, style, baseDir)) / 2;
  drawText(fontId, x, y, text, black, style, baseDir);
}

void GfxRenderer::drawText(const int fontId, const int x, const int y, const char* text, const bool black,
                           const EpdFontFamily::Style style, const BidiUtils::BidiBaseDir baseDir,
                           const int letterSpacingPx) const {
  // cannot draw a NULL / empty string
  if (text == nullptr || *text == '\0') {
    return;
  }

  // Route CJK-bearing strings to the fallback font when the requested font
  // lacks the glyphs (e.g. Chinese book titles drawn with a Latin UI font).
  const int resolvedFontId = resolveTextFontId(fontId, text, style);

  std::string visual;
  const char* renderedText = resolveVisualText(text, visual, baseDir);

  const int yPos = y + getFontAscenderSize(resolvedFontId);
  int lastBaseX = x;
  int lastBaseLeft = 0;
  int lastBaseWidth = 0;
  int lastBaseTop = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance + next kern for snap

  if (fontCacheManager_ && fontCacheManager_->isScanning()) {
    fontCacheManager_->recordText(renderedText, resolvedFontId, style);
    return;
  }

  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return;
  }
  const auto& font = fontIt->second;

  const char* textCursor = renderedText;
  uint32_t cp;
  uint32_t prevCp = 0;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&textCursor)))) {
    // RTL vowel marks (Hebrew niqqud, Arabic harakat) ride the combining-mark
    // path: zero-advance overlays on the preceding base glyph (applyBidiVisual
    // emits base-then-marks per UAX#9 L3). anchorFor pins position-sensitive
    // niqqud (dagesh, shin/sin dots, holam) to their spot on the base; other
    // marks stay centered, raised above the base or (kasra) at their
    // font-native position. Fonts without their glyphs — the built-ins — miss
    // the getGlyph lookup and skip them, as before.
    if (utf8IsCombiningMark(cp) || BidiUtils::isTransparentMark(cp)) {
      const EpdGlyph* combiningGlyph = font.getGlyph(cp, style);
      if (!combiningGlyph) continue;
      const auto anchor = combiningMark::anchorFor(cp);
      const int raiseBy =
          combiningMark::raiseAboveBase(anchor, combiningGlyph->top, combiningGlyph->height, lastBaseTop);
      const int combiningX = combiningMark::anchorOver(anchor, lastBaseX, lastBaseLeft, lastBaseWidth,
                                                       combiningGlyph->left, combiningGlyph->width);
      renderCharImpl<TextRotation::None>(*this, renderMode, font, cp, combiningX, yPos - raiseBy, black, style);
      continue;
    }

    cp = font.applyLigatures(cp, textCursor, style);

    // Differential rounding: snap (previous advance + current kern) as one unit so
    // identical character pairs always produce the same pixel step regardless of
    // where they fall on the line.
    if (prevCp != 0) {
      const auto kernFP = font.getKerning(prevCp, cp, style);  // 4.4 fixed-point kern
      lastBaseX += fp4::toPixel(prevAdvanceFP + kernFP);       // snap 12.4 fixed-point to nearest pixel
    }

    // 用带回退的 getGlyph: 中文串里 ASCII/数字会落到回退拉丁字体, glyph 拿到的是回退字体的字形
    // (advanceX 即拉丁字体的字宽), 后续渲染与推进宽度都据此算, 不会错位。
    const EpdFontFamily* glyphProvider = &font;
    const EpdGlyph* glyph = font.getGlyph(cp, style, glyphProvider);

    lastBaseLeft = glyph ? glyph->left : 0;
    lastBaseWidth = glyph ? glyph->width : 0;
    lastBaseTop = glyph ? glyph->top : 0;
    // 缺字(null glyph)时仍要前进一个字格宽度(=字体 advanceY 的 12.4 定点),
    // 否则后续文字会叠在该 tofu 方块上。方块宽也取 advanceY(见 renderCharImpl), 二者一致。
    {
      const EpdFontData* advFb = font.getData(style);
      const int32_t nullAdvanceFP = advFb ? fp4::fromPixel(static_cast<int>(advFb->advanceY)) : 0;
      prevAdvanceFP = glyph ? glyph->advanceX : nullAdvanceFP;  // 12.4 fixed-point
    }

    const bool isSupSub = (style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0;
    if (isSupSub) {
      // Halve the advance so the cursor advances by the same amount the scaled glyph
      // actually occupies, keeping spacing correct without needing a separate smaller font.
      prevAdvanceFP = (prevAdvanceFP + 1) / 2;
    }
    // [2026-10-28 字间隙·两端对齐散开] letterSpacingPx: 每个主字形在原有 advance 基础上额外前进 N 像素,
    // 使同行字符间插入均匀空隙(阅读器 SD 字体"撑满全屏"用)。12.4 定点: fromPixel(N)。
    // 仅作用于主字形推进, 组合标记(零 advance 叠加)不受影响; 默认 0 = 原行为。
    if (letterSpacingPx > 0) {
      prevAdvanceFP += fp4::fromPixel(letterSpacingPx);
    }

    if (isSupSub) {
      // yPos already carries the vertical offset applied by TextBlock::render().
      renderCharScaled(*this, renderMode, font, cp, lastBaseX, yPos, black, style);
    } else {
      renderCharImpl<TextRotation::None>(*this, renderMode, font, cp, lastBaseX, yPos, black, style);
    }
    prevCp = cp;
  }
}

void GfxRenderer::drawTextScaledNN(const int fontId, const int x, const int y, const char* text,
                                   const int scale, const bool black, const EpdFontFamily::Style style) const {
  // 不能画 NULL / 空串(与 drawText 同口径)。
  if (text == nullptr || *text == '\0') {
    return;
  }
  // 非放大请求直接退化到普通 drawText(完整 bidi/组合符号支持), 本函数只服务 scale>=2。
  if (scale <= 1) {
    drawText(fontId, x, y, text, black, style);
    return;
  }

  // CJK 回退解析: 中文串自动落到已注册的 CJK UI 字体(与 drawText 同一入口, 保证不缺字)。
  const int resolvedFontId = resolveTextFontId(fontId, text, style);

  std::string visual;
  const char* renderedText = resolveVisualText(text, visual, BidiUtils::BidiBaseDir::AUTO);

  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return;
  }
  const auto& font = fontIt->second;

  // y 为文字顶边(与 drawText 同约定): 内部加 ascender 得绘制基准线。
  const int yPos = y + getFontAscenderSize(resolvedFontId);
  int lastBaseX = x;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance (+ next kern, 差分取整)
  uint32_t prevCp = 0;

  const char* textCursor = renderedText;
  uint32_t cp;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&textCursor)))) {
    // 组合附加符号(RTL 元音等)放大路径不支持: 跳过(见头文件注释; 各语言弹窗标题均不含)。
    if (utf8IsCombiningMark(cp) || BidiUtils::isTransparentMark(cp)) {
      continue;
    }

    cp = font.applyLigatures(cp, textCursor, style);

    // 字距差分取整: 与 drawText 完全一致 —— (前一 advances + 当前 kern) 作为整体 12.4 定点取整,
    // 保证相同字符对的步进恒定。
    // [2026-10-27 修复] 放大绘制时字距必须同步 ×scale: 字形被 scale× 放大(占 width×scale 像素),
    //   若仍按 1× advance 推进, 3× 字会按 1× 间距排 → 互相重叠成"缩成一团"; 且居中用的
    //   heroW = getTextWidth×scale, 只有 advance 也 ×scale, 渲染实际宽度才 == heroW, 文字才真正居中。
    if (prevCp != 0) {
      const auto kernFP = font.getKerning(prevCp, cp, style);
      lastBaseX += fp4::toPixel(prevAdvanceFP + kernFP) * scale;  // ×scale: 字距同步放大
    }

    // 用带回退的 getGlyph(与 drawText 同口径): 中文串里 ASCII/数字落到回退拉丁字体,
    // advanceX 即回退字体的字宽, 推进宽度据此算, 不会错位。
    const EpdFontFamily* glyphProvider = &font;
    const EpdGlyph* glyph = font.getGlyph(cp, style, glyphProvider);
    {
      const EpdFontData* advFb = font.getData(style);
      const int32_t nullAdvanceFP = advFb ? fp4::fromPixel(static_cast<int>(advFb->advanceY)) : 0;
      prevAdvanceFP = glyph ? glyph->advanceX : nullAdvanceFP;  // 12.4 fixed-point
    }

    renderCharUpscaled(*this, font, cp, lastBaseX, yPos, black, style, scale);
    prevCp = cp;
  }
}

namespace {
const char* resolveVisualText(const char* text, std::string& visualBuffer, const BidiUtils::BidiBaseDir baseDir) {
  if (!text || *text == '\0') return text;

  if (baseDir != BidiUtils::BidiBaseDir::RTL) {
    // Byte-level scan: skip BiDi when no RTL script lead bytes are present.
    // Hebrew UTF-8 lead bytes: 0xD6-0xD7; Arabic/Syriac: 0xD8-0xDB.
    // This covers all RTL content without false negatives and avoids triggering
    // the full UAX#9 algorithm for Latin-extended, em-dashes, accented text, etc.
    bool hasRtlBytes = false;
    for (const unsigned char* q = reinterpret_cast<const unsigned char*>(text); *q; ++q) {
      if (*q >= 0xD6 && *q <= 0xDB) {
        hasRtlBytes = true;
        break;
      }
    }
    if (!hasRtlBytes) return text;
  }

  if (BidiUtils::applyBidiVisual(text, visualBuffer, static_cast<int>(baseDir)) && !visualBuffer.empty()) {
    return visualBuffer.c_str();
  }
  return text;
}
}  // namespace

void GfxRenderer::drawLine(int x1, int y1, int x2, int y2, const bool state) const {
  if (fontCacheManager_ && fontCacheManager_->isScanning()) return;
  if (x1 == x2) {
    if (y2 < y1) {
      std::swap(y1, y2);
    }
    for (int y = y1; y <= y2; y++) {
      drawPixel(x1, y, state);
    }
  } else if (y1 == y2) {
    if (x2 < x1) {
      std::swap(x1, x2);
    }
    for (int x = x1; x <= x2; x++) {
      drawPixel(x, y1, state);
    }
  } else {
    // Bresenham's line algorithm — integer arithmetic only
    int dx = x2 - x1;
    int dy = y2 - y1;
    int sx = (dx > 0) ? 1 : -1;
    int sy = (dy > 0) ? 1 : -1;
    dx = sx * dx;  // abs
    dy = sy * dy;  // abs

    int err = dx - dy;
    while (true) {
      drawPixel(x1, y1, state);
      if (x1 == x2 && y1 == y2) break;
      int e2 = 2 * err;
      if (e2 > -dy) {
        err -= dy;
        x1 += sx;
      }
      if (e2 < dx) {
        err += dx;
        y1 += sy;
      }
    }
  }
}

void GfxRenderer::drawLine(int x1, int y1, int x2, int y2, const int lineWidth, const bool state) const {
  for (int i = 0; i < lineWidth; i++) {
    drawLine(x1, y1 + i, x2, y2 + i, state);
  }
}

void GfxRenderer::drawRect(const int x, const int y, const int width, const int height, const bool state) const {
  drawLine(x, y, x + width - 1, y, state);
  drawLine(x + width - 1, y, x + width - 1, y + height - 1, state);
  drawLine(x + width - 1, y + height - 1, x, y + height - 1, state);
  drawLine(x, y, x, y + height - 1, state);
}

// Border is inside the rectangle
void GfxRenderer::drawRect(const int x, const int y, const int width, const int height, const int lineWidth,
                           const bool state) const {
  for (int i = 0; i < lineWidth; i++) {
    drawLine(x + i, y + i, x + width - i, y + i, state);
    drawLine(x + width - i, y + i, x + width - i, y + height - i, state);
    drawLine(x + width - i, y + height - i, x + i, y + height - i, state);
    drawLine(x + i, y + height - i, x + i, y + i, state);
  }
}

void GfxRenderer::drawArc(const int maxRadius, const int cx, const int cy, const int xDir, const int yDir,
                          const int lineWidth, const bool state) const {
  const int stroke = std::min(lineWidth, maxRadius);
  const int innerRadius = std::max(maxRadius - stroke, 0);
  const int outerRadius = maxRadius;

  if (outerRadius <= 0) {
    return;
  }

  const int outerRadiusSq = outerRadius * outerRadius;
  const int innerRadiusSq = innerRadius * innerRadius;

  int xOuter = outerRadius;
  int xInner = innerRadius;

  for (int dy = 0; dy <= outerRadius; ++dy) {
    while (xOuter > 0 && (xOuter * xOuter + dy * dy) > outerRadiusSq) {
      --xOuter;
    }
    // Keep the smallest x that still lies outside/at the inner radius,
    // i.e. (x^2 + y^2) >= innerRadiusSq.
    while (xInner > 0 && ((xInner - 1) * (xInner - 1) + dy * dy) >= innerRadiusSq) {
      --xInner;
    }

    if (xOuter < xInner) {
      continue;
    }

    const int x0 = cx + xDir * xInner;
    const int x1 = cx + xDir * xOuter;
    const int left = std::min(x0, x1);
    const int width = std::abs(x1 - x0) + 1;
    const int py = cy + yDir * dy;

    if (width > 0) {
      fillRect(left, py, width, 1, state);
    }
  }
};

// Border is inside the rectangle, rounded corners
void GfxRenderer::drawRoundedRect(const int x, const int y, const int width, const int height, const int lineWidth,
                                  const int cornerRadius, bool state) const {
  drawRoundedRect(x, y, width, height, lineWidth, cornerRadius, true, true, true, true, state);
}

// Border is inside the rectangle, rounded corners
void GfxRenderer::drawRoundedRect(const int x, const int y, const int width, const int height, const int lineWidth,
                                  const int cornerRadius, bool roundTopLeft, bool roundTopRight, bool roundBottomLeft,
                                  bool roundBottomRight, bool state) const {
  if (lineWidth <= 0 || width <= 0 || height <= 0) {
    return;
  }

  const int maxRadius = std::min({cornerRadius, width / 2, height / 2});
  if (maxRadius <= 0) {
    drawRect(x, y, width, height, lineWidth, state);
    return;
  }

  const int stroke = std::min(lineWidth, maxRadius);
  const int right = x + width - 1;
  const int bottom = y + height - 1;

  const int horizontalWidth = width - 2 * maxRadius;
  if (horizontalWidth > 0) {
    if (roundTopLeft || roundTopRight) {
      fillRect(x + maxRadius, y, horizontalWidth, stroke, state);
    }
    if (roundBottomLeft || roundBottomRight) {
      fillRect(x + maxRadius, bottom - stroke + 1, horizontalWidth, stroke, state);
    }
  }

  const int verticalHeight = height - 2 * maxRadius;
  if (verticalHeight > 0) {
    if (roundTopLeft || roundBottomLeft) {
      fillRect(x, y + maxRadius, stroke, verticalHeight, state);
    }
    if (roundTopRight || roundBottomRight) {
      fillRect(right - stroke + 1, y + maxRadius, stroke, verticalHeight, state);
    }
  }

  if (roundTopLeft) {
    drawArc(maxRadius, x + maxRadius, y + maxRadius, -1, -1, lineWidth, state);
  }
  if (roundTopRight) {
    drawArc(maxRadius, right - maxRadius, y + maxRadius, 1, -1, lineWidth, state);
  }
  if (roundBottomRight) {
    drawArc(maxRadius, right - maxRadius, bottom - maxRadius, 1, 1, lineWidth, state);
  }
  if (roundBottomLeft) {
    drawArc(maxRadius, x + maxRadius, bottom - maxRadius, -1, 1, lineWidth, state);
  }
}

void GfxRenderer::fillRect(const int x, const int y, const int width, const int height, const bool state) const {
  if (state) {
    fillRectImpl<Color::Black>(x, y, width, height);
  } else {
    fillRectImpl<Color::White>(x, y, width, height);
  }
}

// NOTE: Those are in critical path, and need to be templated to avoid runtime checks for every pixel.
// Any branching must be done outside the loops to avoid performance degradation.
template <>
void GfxRenderer::drawPixelDither<Color::Clear>(const int x, const int y) const {
  // Do nothing
}

template <>
void GfxRenderer::drawPixelDither<Color::Black>(const int x, const int y) const {
  drawPixel(x, y, true);
}

template <>
void GfxRenderer::drawPixelDither<Color::White>(const int x, const int y) const {
  drawPixel(x, y, false);
}

template <>
void GfxRenderer::drawPixelDither<Color::LightGray>(const int x, const int y) const {
  drawPixel(x, y, x % 2 == 0 && y % 2 == 0);
}

template <>
void GfxRenderer::drawPixelDither<Color::DarkGray>(const int x, const int y) const {
  drawPixel(x, y, (x + y) % 2 == 0);  // TODO: maybe find a better pattern?
}

void GfxRenderer::fillRectDither(const int x, const int y, const int width, const int height, Color color) const {
  switch (color) {
    case Color::Clear:
      break;
    case Color::Black:
      fillRectImpl<Color::Black>(x, y, width, height);
      break;
    case Color::White:
      fillRectImpl<Color::White>(x, y, width, height);
      break;
    case Color::LightGray:
      fillRectImpl<Color::LightGray>(x, y, width, height);
      break;
    case Color::DarkGray:
      fillRectImpl<Color::DarkGray>(x, y, width, height);
      break;
  }
}

template <Color C>
void GfxRenderer::fillRectImpl(const int x, const int y, const int width, const int height) const {
  if constexpr (C == Color::Clear) return;
  if (width <= 0 || height <= 0) return;
  if (fontCacheManager_ && fontCacheManager_->isScanning()) return;

  // Clip in logical space.
  const int screenW = getScreenWidth();
  const int screenH = getScreenHeight();
  const int lx0 = std::max(0, x);
  const int ly0 = std::max(0, y);
  const int lx1 = std::min(screenW, x + width);
  const int ly1 = std::min(screenH, y + height);
  if (lx0 >= lx1 || ly0 >= ly1) return;

  // Rotate the two opposing logical corners into physical-framebuffer space.
  // The bounding rect in physical space is the rect we need to fill — rotation
  // is rigid (no shear/stretch) so the bbox of the two corners IS the rect.
  int paX, paY, pbX, pbY;
  rotateCoordinates(orientation, lx0, ly0, &paX, &paY, panelWidth, panelHeight);
  rotateCoordinates(orientation, lx1 - 1, ly1 - 1, &pbX, &pbY, panelWidth, panelHeight);

  const int phyX0 = std::min(paX, pbX);
  const int phyX1 = std::max(paX, pbX);  // inclusive
  int phyY0 = std::min(paY, pbY);
  int phyY1 = std::max(paY, pbY);

  // Strip mode: clip Y range to the active band and redirect writes.
  uint8_t* target = getWriteTarget();
  // 防御: frameBuffer 在堆损坏(典型为 SD 卡故障引发的相邻堆被踩)时可能被覆盖成 0,
  // 此处若为空则跳过本帧绘制(避免 LoadProhibited 导致 Guru Meditation 整机重启);
  // 下一帧若已恢复仍可正常出图。根因仍需从 SD/堆损坏侧根除。
  if (!target) {
    LOG_ERR("GFX", "fillRect: write target is null (frameBuffer corrupted?), skip");
    return;
  }
  const int originY = getWriteOriginY();
  const int writeRows = getWriteRows();
  phyY0 = std::max(phyY0, originY);
  phyY1 = std::min(phyY1, originY + writeRows - 1);
  if (phyY0 > phyY1) return;

  // Bit/byte layout: MSB-first within a byte, so phyX → bit (7 - (phyX & 7)).
  // Head and tail masks cover only the in-rect bits of the first/last byte.
  const int byteStart = phyX0 >> 3;
  const int byteEnd = phyX1 >> 3;  // inclusive
  const uint8_t headMask = static_cast<uint8_t>(0xFFu >> (phyX0 & 7));
  const uint8_t tailMask = static_cast<uint8_t>(0xFFu << (7 - (phyX1 & 7)));
  const int32_t panelStride = static_cast<int32_t>(panelWidthBytes);

  if constexpr (C == Color::Black || C == Color::White) {
    // Solid fill. Framebuffer: 0 = black, 1 = white.
    const uint8_t fillByte = (C == Color::Black) ? 0x00u : 0xFFu;
    for (int py = phyY0; py <= phyY1; ++py) {
      uint8_t* row = target + static_cast<int32_t>(py - originY) * panelStride;
      if (byteStart == byteEnd) {
        const uint8_t mask = headMask & tailMask;
        if constexpr (C == Color::Black) {
          row[byteStart] &= static_cast<uint8_t>(~mask);
        } else {
          row[byteStart] |= mask;
        }
      } else {
        if constexpr (C == Color::Black) {
          row[byteStart] &= static_cast<uint8_t>(~headMask);
          if (byteEnd > byteStart + 1) {
            memset(row + byteStart + 1, fillByte, byteEnd - byteStart - 1);
          }
          row[byteEnd] &= static_cast<uint8_t>(~tailMask);
        } else {
          row[byteStart] |= headMask;
          if (byteEnd > byteStart + 1) {
            memset(row + byteStart + 1, fillByte, byteEnd - byteStart - 1);
          }
          row[byteEnd] |= tailMask;
        }
      }
    }
  } else {
    // Dither (LightGray / DarkGray). Both patterns have period 2 in logical
    // (x, y), so per physical row we precompute one byte that represents the
    // pattern across an 8-pixel stretch — every full byte in the row uses
    // that same value.
    //
    // dlxPerPhyX / dlyPerPhyX: how logical (x, y) change as phyX increments
    // along a physical row. Derived from inverting rotateCoordinates.
    int dlxPerPhyX = 0, dlyPerPhyX = 0;
    switch (orientation) {
      case Portrait:
        dlxPerPhyX = 0;
        dlyPerPhyX = 1;
        break;
      case PortraitInverted:
        dlxPerPhyX = 0;
        dlyPerPhyX = -1;
        break;
      case LandscapeClockwise:
        dlxPerPhyX = -1;
        dlyPerPhyX = 0;
        break;
      case LandscapeCounterClockwise:
        dlxPerPhyX = 1;
        dlyPerPhyX = 0;
        break;
    }

    // The dither pattern has period 2 in logical space, and each orientation
    // maps py to logical coords with a fixed parity relationship. The
    // blackMask byte therefore repeats with period 2 in py. Precompute both
    // variants outside the row loop to eliminate the per-row switch + 8-bit
    // construction loop.
    uint8_t blackMasks[2];
    for (int parityIdx = 0; parityIdx < 2; ++parityIdx) {
      const int samplePy = phyY0 + parityIdx;
      int lxBase = 0, lyBase = 0;
      switch (orientation) {
        case Portrait:
          lxBase = panelHeight - 1 - samplePy;
          lyBase = byteStart * 8;
          break;
        case PortraitInverted:
          lxBase = samplePy;
          lyBase = panelWidth - 1 - byteStart * 8;
          break;
        case LandscapeClockwise:
          lxBase = panelWidth - 1 - byteStart * 8;
          lyBase = panelHeight - 1 - samplePy;
          break;
        case LandscapeCounterClockwise:
          lxBase = byteStart * 8;
          lyBase = samplePy;
          break;
      }
      uint8_t mask = 0;
      for (int b = 0; b < 8; ++b) {
        const int lx = lxBase + b * dlxPerPhyX;
        const int ly = lyBase + b * dlyPerPhyX;
        bool isBlack;
        if constexpr (C == Color::LightGray) {
          isBlack = ((lx & 1) == 0) && ((ly & 1) == 0);
        } else {  // DarkGray
          isBlack = (((lx + ly) & 1) == 0);
        }
        if (isBlack) mask |= static_cast<uint8_t>(1u << (7 - b));
      }
      blackMasks[samplePy & 1] = mask;
    }

    for (int py = phyY0; py <= phyY1; ++py) {
      const uint8_t blackMask = blackMasks[py & 1];
      const uint8_t whiteMask = static_cast<uint8_t>(~blackMask);

      // Dither writes BOTH inks (the slow path called drawPixel for every
      // pixel — setting or clearing — so we must do the same). Inside the
      // rect mask: write whiteMask (1s where white, 0s where black). Outside
      // the rect mask: leave the framebuffer untouched.
      uint8_t* row = target + static_cast<int32_t>(py - originY) * panelStride;
      if (byteStart == byteEnd) {
        const uint8_t rectMask = headMask & tailMask;
        row[byteStart] = static_cast<uint8_t>((row[byteStart] & ~rectMask) | (rectMask & whiteMask));
      } else {
        row[byteStart] = static_cast<uint8_t>((row[byteStart] & ~headMask) | (headMask & whiteMask));
        if (byteEnd > byteStart + 1) {
          // Period 2, so every full byte in this row is exactly whiteMask.
          memset(row + byteStart + 1, whiteMask, byteEnd - byteStart - 1);
        }
        row[byteEnd] = static_cast<uint8_t>((row[byteEnd] & ~tailMask) | (tailMask & whiteMask));
      }
    }
  }
}

template void GfxRenderer::fillRectImpl<Color::Black>(int, int, int, int) const;
template void GfxRenderer::fillRectImpl<Color::White>(int, int, int, int) const;
template void GfxRenderer::fillRectImpl<Color::LightGray>(int, int, int, int) const;
template void GfxRenderer::fillRectImpl<Color::DarkGray>(int, int, int, int) const;

void GfxRenderer::maskRoundedRectOutsideCorners(const int x, const int y, const int width, const int height,
                                                const int radius, const Color color) const {
  if (radius <= 0 || color == Color::Clear) {
    return;
  }

  const int rr = radius - 1;
  const int rr2 = rr * rr;
  for (int dy = 0; dy < radius; dy++) {
    for (int dx = 0; dx < radius; dx++) {
      const int tx = rr - dx;
      const int ty = rr - dy;
      if (tx * tx + ty * ty > rr2) {
        if (color == Color::White || color == Color::Black) {
          bool state = color == Color::Black;
          drawPixel(x + dx, y + dy, state);                           // top-left
          drawPixel(x + width - 1 - dx, y + dy, state);               // top-right
          drawPixel(x + dx, y + height - 1 - dy, state);              // bottom-left
          drawPixel(x + width - 1 - dx, y + height - 1 - dy, state);  // bottom-right
        } else if (color == Color::LightGray) {
          drawPixelDither<Color::LightGray>(x + dx, y + dy);                           // top-left
          drawPixelDither<Color::LightGray>(x + width - 1 - dx, y + dy);               // top-right
          drawPixelDither<Color::LightGray>(x + dx, y + height - 1 - dy);              // bottom-left
          drawPixelDither<Color::LightGray>(x + width - 1 - dx, y + height - 1 - dy);  // bottom-right
        } else if (color == Color::DarkGray) {
          drawPixelDither<Color::DarkGray>(x + dx, y + dy);                           // top-left
          drawPixelDither<Color::DarkGray>(x + width - 1 - dx, y + dy);               // top-right
          drawPixelDither<Color::DarkGray>(x + dx, y + height - 1 - dy);              // bottom-left
          drawPixelDither<Color::DarkGray>(x + width - 1 - dx, y + height - 1 - dy);  // bottom-right
        }
      }
    }
  }
}

template <Color color>
void GfxRenderer::fillArc(const int maxRadius, const int cx, const int cy, const int xDir, const int yDir) const {
  if (maxRadius <= 0) return;

  if constexpr (color == Color::Clear) {
    return;
  }

  const int radiusSq = maxRadius * maxRadius;

  // Avoid sqrt by scanning from outer radius inward while y grows.
  int x = maxRadius;
  for (int dy = 0; dy <= maxRadius; ++dy) {
    while (x > 0 && (x * x + dy * dy) > radiusSq) {
      --x;
    }
    if (x < 0) break;

    const int py = cy + yDir * dy;
    if (py < 0 || py >= getScreenHeight()) continue;

    int x0 = cx;
    int x1 = cx + xDir * x;
    if (x0 > x1) std::swap(x0, x1);
    const int width = x1 - x0 + 1;

    if (width <= 0) continue;

    if constexpr (color == Color::Black) {
      fillRect(x0, py, width, 1, true);
    } else if constexpr (color == Color::White) {
      fillRect(x0, py, width, 1, false);
    } else {
      // LightGray / DarkGray: use existing dithered fill path.
      fillRectDither(x0, py, width, 1, color);
    }
  }
}

void GfxRenderer::fillRoundedRect(const int x, const int y, const int width, const int height, const int cornerRadius,
                                  const Color color) const {
  fillRoundedRect(x, y, width, height, cornerRadius, true, true, true, true, color);
}

void GfxRenderer::fillRoundedRect(const int x, const int y, const int width, const int height, const int cornerRadius,
                                  bool roundTopLeft, bool roundTopRight, bool roundBottomLeft, bool roundBottomRight,
                                  const Color color) const {
  if (width <= 0 || height <= 0) {
    return;
  }

  // Assume if we're not rounding all corners then we are only rounding one side
  const int roundedSides = (!roundTopLeft || !roundTopRight || !roundBottomLeft || !roundBottomRight) ? 1 : 2;
  const int maxRadius = std::min({cornerRadius, width / roundedSides, height / roundedSides});
  if (maxRadius <= 0) {
    fillRectDither(x, y, width, height, color);
    return;
  }

  const int horizontalWidth = width - 2 * maxRadius;
  if (horizontalWidth > 0) {
    fillRectDither(x + maxRadius + 1, y, horizontalWidth - 2, height, color);
  }

  const int leftFillTop = y + (roundTopLeft ? (maxRadius + 1) : 0);
  const int leftFillBottom = y + height - 1 - (roundBottomLeft ? (maxRadius + 1) : 0);
  if (leftFillBottom >= leftFillTop) {
    fillRectDither(x, leftFillTop, maxRadius + 1, leftFillBottom - leftFillTop + 1, color);
  }

  const int rightFillTop = y + (roundTopRight ? (maxRadius + 1) : 0);
  const int rightFillBottom = y + height - 1 - (roundBottomRight ? (maxRadius + 1) : 0);
  if (rightFillBottom >= rightFillTop) {
    fillRectDither(x + width - maxRadius - 1, rightFillTop, maxRadius + 1, rightFillBottom - rightFillTop + 1, color);
  }

  auto fillArcTemplated = [this](int maxRadius, int cx, int cy, int xDir, int yDir, Color color) {
    switch (color) {
      case Color::Clear:
        break;
      case Color::Black:
        fillArc<Color::Black>(maxRadius, cx, cy, xDir, yDir);
        break;
      case Color::White:
        fillArc<Color::White>(maxRadius, cx, cy, xDir, yDir);
        break;
      case Color::LightGray:
        fillArc<Color::LightGray>(maxRadius, cx, cy, xDir, yDir);
        break;
      case Color::DarkGray:
        fillArc<Color::DarkGray>(maxRadius, cx, cy, xDir, yDir);
        break;
    }
  };

  if (roundTopLeft) {
    fillArcTemplated(maxRadius, x + maxRadius, y + maxRadius, -1, -1, color);
  }

  if (roundTopRight) {
    fillArcTemplated(maxRadius, x + width - maxRadius - 1, y + maxRadius, 1, -1, color);
  }

  if (roundBottomRight) {
    fillArcTemplated(maxRadius, x + width - maxRadius - 1, y + height - maxRadius - 1, 1, 1, color);
  }

  if (roundBottomLeft) {
    fillArcTemplated(maxRadius, x + maxRadius, y + height - maxRadius - 1, -1, 1, color);
  }
}

void GfxRenderer::drawImage(const uint8_t bitmap[], const int x, const int y, const int width, const int height) const {
  // [2026-10-16] PortraitInverted 必须把位图在物理屏上渲染成 Portrait 输出的【180° 旋转】。
  //   原因: 原实现只旋转"绘制原点"(rotateCoordinates), 字节级 blit 不旋转位图像素(源码 // TODO: Rotate bits)。
  //   而 Logo100/Logo120/MoonIcon/LoadingIcon 等都是按 Portrait 预编码 90° CCW 的 1bpp 位图:
  //     在 Portrait 下, 预编码 90° CCW + 原点 90° CW 原点变换 = 正立图标(实测正确)。
  //   在 PortraitInverted(设备物理翻转 180°)下, 用户倒持设备时看到正立图标的充要条件是:
  //     物理像素 = Portrait 物理结果的精确 180° 旋转。
  //   若直接把位图按逻辑 (x+col, y+row) 交给 drawPixel(PI 套用 90° CCW) 只会得到 90° CCW, 差 90°(实测如此)。
  //   正确做法: 逐像素取出位图 (row,col), 放到【逻辑坐标 Lx=x+(height-1-row), Ly=y+col】, 再交 drawPixel 套 PI 旋转:
  //     drawPixel(PI): physical = (panelWidth-1-Ly, Lx) = (799-(y+col), x+height-1-row)
  //     Portrait 物理输出 = (y+col, 479-x-height+row); 其 180° 旋转 = (799-y-col, x+height-row)
  //     ⇒ 本分支 = Portrait 物理结果的 180° 旋转(仅 1px 量级差异, 位图尺寸可忽略) ⇒ 倒持设备看到正立图标。
  //   这些图标均 ≤120×120, 逐像素成本可忽略。位图格式: 1bpp、行主序、MSB-first、bit==0=ink(见 Logo100.h/Logo120.h 注释)。
  if (orientation == PortraitInverted) {
    const int rowBytes = (width + 7) / 8;  // 源位图每行字节数(1bpp, MSB-first)
    for (int row = 0; row < height; ++row) {
      const int rowBase = row * rowBytes;
      for (int col = 0; col < width; ++col) {
        const uint8_t byte = bitmap[rowBase + (col >> 3)];
        if (((byte >> (7 - (col & 7))) & 1) == 0) {  // bit==0 → 有墨(黑)
          // 逻辑坐标做 90° 转置(flip row 轴), 使 drawPixel(PI) 套用后整体 = Portrait 的 180° 旋转。
          drawPixel(x + (height - 1 - row), y + col, true);
        }
      }
    }
    return;
  }

  int rotatedX = 0;
  int rotatedY = 0;
  rotateCoordinates(orientation, x, y, &rotatedX, &rotatedY, panelWidth, panelHeight);
  // Rotate origin corner
  switch (orientation) {
    case Portrait:
      rotatedY = rotatedY - height;
      break;
    case PortraitInverted:
      rotatedX = rotatedX - width;
      break;
    case LandscapeClockwise:
      rotatedY = rotatedY - height;
      rotatedX = rotatedX - width;
      break;
    case LandscapeCounterClockwise:
      break;
  }
  // TODO: Rotate bits
  display.drawImage(bitmap, rotatedX, rotatedY, width, height);
}

void GfxRenderer::drawIcon(const uint8_t bitmap[], const int x, const int y, const int size) const {
  // Plot the icon pixel-by-pixel through drawPixel (which applies the orientation
  // transform) instead of the byte-aligned framebuffer blit. The blit snaps the
  // icon's position to 8px (one byte) along the rotated axis, which prevents it
  // from aligning with adjacent text; per-pixel plotting is pixel-precise.
  // Icons are square and 1bpp (MSB-first, bit==0 = ink). The (size-1-row, col)
  // mapping reproduces the Portrait orientation the blit produced; drawIcon is
  // only called by the UI themes, which all render in forced Portrait.
  const int rowBytes = (size + 7) / 8;
  for (int row = 0; row < size; row++) {
    for (int col = 0; col < size; col++) {
      const uint8_t byte = bitmap[row * rowBytes + (col >> 3)];
      const bool ink = ((byte >> (7 - (col & 7))) & 1) == 0;
      if (ink) {
        drawPixel(x + (size - 1 - row), y + col, true);
      }
    }
  }
}

void GfxRenderer::drawBitmap(const Bitmap& bitmap, const int x, const int y, const int maxWidth, const int maxHeight,
                             const float cropX, const float cropY) const {
  if (fontCacheManager_ && fontCacheManager_->isScanning()) return;
  // For 1-bit bitmaps, use optimized 1-bit rendering path (no crop support for 1-bit)
  if (bitmap.is1Bit() && cropX == 0.0f && cropY == 0.0f) {
    drawBitmap1Bit(bitmap, x, y, maxWidth, maxHeight);
    return;
  }

  float scale = 1.0f;
  bool isScaled = false;
  int cropPixX = std::floor(bitmap.getWidth() * cropX / 2.0f);
  int cropPixY = std::floor(bitmap.getHeight() * cropY / 2.0f);
  LOG_DBG("GFX", "Cropping %dx%d by %dx%d pix, is %s", bitmap.getWidth(), bitmap.getHeight(), cropPixX, cropPixY,
          bitmap.isTopDown() ? "top-down" : "bottom-up");

  const float croppedWidth = (1.0f - cropX) * static_cast<float>(bitmap.getWidth());
  const float croppedHeight = (1.0f - cropY) * static_cast<float>(bitmap.getHeight());
  bool hasTargetBounds = false;
  float fitScale = 1.0f;

  if (maxWidth > 0 && croppedWidth > 0.0f) {
    fitScale = static_cast<float>(maxWidth) / croppedWidth;
    hasTargetBounds = true;
  }

  if (maxHeight > 0 && croppedHeight > 0.0f) {
    const float heightScale = static_cast<float>(maxHeight) / croppedHeight;
    fitScale = hasTargetBounds ? std::min(fitScale, heightScale) : heightScale;
    hasTargetBounds = true;
  }

  if (hasTargetBounds && fitScale < 1.0f) {
    scale = fitScale;
    isScaled = true;
  }
  LOG_DBG("GFX", "Scaling by %f - %s", scale, isScaled ? "scaled" : "not scaled");

  // Calculate output row size (2 bits per pixel, packed into bytes)
  // IMPORTANT: Use int, not uint8_t, to avoid overflow for images > 1020 pixels wide
  const int outputRowSize = (bitmap.getWidth() + 3) / 4;
  auto* outputRow = static_cast<uint8_t*>(malloc(outputRowSize));
  auto* rowBytes = static_cast<uint8_t*>(malloc(bitmap.getRowBytes()));

  if (!outputRow || !rowBytes) {
    LOG_ERR("GFX", "!! Failed to allocate BMP row buffers");
    free(outputRow);
    free(rowBytes);
    return;
  }

  for (int bmpY = 0; bmpY < (bitmap.getHeight() - cropPixY); bmpY++) {
    // 每解完一行喂一次看门狗: 单行 = 一次 SD 整行读 + 全宽逐像素抖动, 耗时远小于 TWDT 窗口(5s),
    // 但不喂的话"全高 × 全宽"累积起来必然超时(详见上方 feedWatchdogIfSubscribed 注释)。
    feedWatchdogIfSubscribed();
    // The BMP's (0, 0) is the bottom-left corner (if the height is positive, top-left if negative).
    // Screen's (0, 0) is the top-left corner.
    int screenY = -cropPixY + (bitmap.isTopDown() ? bmpY : bitmap.getHeight() - 1 - bmpY);
    if (isScaled) {
      screenY = std::floor(screenY * scale);
    }
    screenY += y;  // the offset should not be scaled
    if (screenY >= getScreenHeight()) {
      break;
    }

    if (bitmap.readNextRow(outputRow, rowBytes) != BmpReaderError::Ok) {
      LOG_ERR("GFX", "Failed to read row %d from bitmap", bmpY);
      free(outputRow);
      free(rowBytes);
      return;
    }

    if (screenY < 0) {
      continue;
    }

    if (bmpY < cropPixY) {
      // Skip the row if it's outside the crop area
      continue;
    }

    for (int bmpX = cropPixX; bmpX < bitmap.getWidth() - cropPixX; bmpX++) {
      int screenX = bmpX - cropPixX;
      if (isScaled) {
        screenX = std::floor(screenX * scale);
      }
      screenX += x;  // the offset should not be scaled
      if (screenX >= getScreenWidth()) {
        break;
      }
      if (screenX < 0) {
        continue;
      }

      const uint8_t val = outputRow[bmpX / 4] >> (6 - ((bmpX * 2) % 8)) & 0x3;

      // [e39p1 壁纸糊黑修复 2026-09-04] 原判据 `val < 3` 把 2-bit 的 4 级灰阶里 0/1/2 【三档全判成黑】,
      //   只有 3(纯白)才留白 —— 实测暗背景照片整屏 91.9% 落墨(参考机 FS 只有 77.1%), 观感就是
      //   "对比度过高、完全看不出背景、一团黑"。改为把 code 经 kGray2BitLut 还原回它代表的灰度、
      //   再交给 quantize1bitWide 做全范围噪声抖动: 实测 76.8% 落墨, 与参考机 77.1% 几乎重合。
      //   LUT 必须用 AtkinsonDitherer 实际写入 BMP 的量化值(15/30/80/210, 为 X4 灰度屏调优),
      //   不能拍脑袋用线性的 0/85/170/255 —— 后者实测 58.5% 落墨, 整体明显偏亮(见 gray2bit_verify.png)。
      //   仍用【哈希噪声】而非固定 Bayer 矩阵: 上游 2-bit BMP 已经过 Atkinson 抖动, 固定矩阵会与之
      //   打拍产生规则摩尔纹, 噪声阈值无周期则不会。
      static constexpr uint8_t kGray2BitLut[4] = {15, 30, 80, 210};  // 与 BitmapHelpers.h 的 AtkinsonDitherer 量化值保持一致
      if (renderMode == BW && quantize1bitWide(kGray2BitLut[val], screenX, screenY) == 0) {
        drawPixel(screenX, screenY);
      } else if (renderMode == GRAYSCALE_MSB && (val == 1 || val == 2)) {
        drawPixel(screenX, screenY, false);
      } else if (renderMode == GRAYSCALE_LSB && val == 1) {
        drawPixel(screenX, screenY, false);
      }
    }
  }

  free(outputRow);
  free(rowBytes);
}

void GfxRenderer::drawBitmap1Bit(const Bitmap& bitmap, const int x, const int y, const int maxWidth,
                                 const int maxHeight) const {
  float scale = 1.0f;
  bool isScaled = false;
  if (maxWidth > 0 && bitmap.getWidth() > maxWidth) {
    scale = static_cast<float>(maxWidth) / static_cast<float>(bitmap.getWidth());
    isScaled = true;
  }
  if (maxHeight > 0 && bitmap.getHeight() > maxHeight) {
    scale = std::min(scale, static_cast<float>(maxHeight) / static_cast<float>(bitmap.getHeight()));
    isScaled = true;
  }

  // For 1-bit BMP, output is still 2-bit packed (for consistency with readNextRow)
  const int outputRowSize = (bitmap.getWidth() + 3) / 4;
  auto* outputRow = static_cast<uint8_t*>(malloc(outputRowSize));
  auto* rowBytes = static_cast<uint8_t*>(malloc(bitmap.getRowBytes()));

  if (!outputRow || !rowBytes) {
    LOG_ERR("GFX", "!! Failed to allocate 1-bit BMP row buffers");
    free(outputRow);
    free(rowBytes);
    return;
  }

  for (int bmpY = 0; bmpY < bitmap.getHeight(); bmpY++) {
    feedWatchdogIfSubscribed();  // 同 drawBitmap: 逐行喂狗, 防整图解码超时触发 TWDT
    // Read rows sequentially using readNextRow
    if (bitmap.readNextRow(outputRow, rowBytes) != BmpReaderError::Ok) {
      LOG_ERR("GFX", "Failed to read row %d from 1-bit bitmap", bmpY);
      free(outputRow);
      free(rowBytes);
      return;
    }

    // Calculate screen Y based on whether BMP is top-down or bottom-up
    const int bmpYOffset = bitmap.isTopDown() ? bmpY : bitmap.getHeight() - 1 - bmpY;
    int screenY = y + (isScaled ? static_cast<int>(std::floor(bmpYOffset * scale)) : bmpYOffset);
    if (screenY >= getScreenHeight()) {
      continue;  // Continue reading to keep row counter in sync
    }
    if (screenY < 0) {
      continue;
    }

    for (int bmpX = 0; bmpX < bitmap.getWidth(); bmpX++) {
      int screenX = x + (isScaled ? static_cast<int>(std::floor(bmpX * scale)) : bmpX);
      if (screenX >= getScreenWidth()) {
        break;
      }
      if (screenX < 0) {
        continue;
      }

      // Get 2-bit value (result of readNextRow quantization)
      const uint8_t val = outputRow[bmpX / 4] >> (6 - ((bmpX * 2) % 8)) & 0x3;

      // For 1-bit source: 0 or 1 -> map to black (0,1,2) or white (3)
      // val < 3 means black pixel (draw it)
      if (val < 3) {
        drawPixel(screenX, screenY, true);
      }
      // White pixels (val == 3) are not drawn (leave background)
    }
  }

  free(outputRow);
  free(rowBytes);
}

void GfxRenderer::fillPolygon(const int* xPoints, const int* yPoints, int numPoints, bool state) const {
  if (numPoints < 3) return;

  // Find bounding box
  int minY = yPoints[0], maxY = yPoints[0];
  for (int i = 1; i < numPoints; i++) {
    if (yPoints[i] < minY) minY = yPoints[i];
    if (yPoints[i] > maxY) maxY = yPoints[i];
  }

  // Clip to screen
  if (minY < 0) minY = 0;
  if (maxY >= getScreenHeight()) maxY = getScreenHeight() - 1;

  // Allocate node buffer for scanline algorithm
  auto* nodeX = static_cast<int*>(malloc(numPoints * sizeof(int)));
  if (!nodeX) {
    LOG_ERR("GFX", "!! Failed to allocate polygon node buffer");
    return;
  }

  // Scanline fill algorithm
  for (int scanY = minY; scanY <= maxY; scanY++) {
    int nodes = 0;

    // Find all intersection points with edges
    int j = numPoints - 1;
    for (int i = 0; i < numPoints; i++) {
      if ((yPoints[i] < scanY && yPoints[j] >= scanY) || (yPoints[j] < scanY && yPoints[i] >= scanY)) {
        // Calculate X intersection using fixed-point to avoid float
        int dy = yPoints[j] - yPoints[i];
        if (dy != 0) {
          nodeX[nodes++] = xPoints[i] + (scanY - yPoints[i]) * (xPoints[j] - xPoints[i]) / dy;
        }
      }
      j = i;
    }

    // Sort nodes by X
    std::sort(nodeX, nodeX + nodes);

    // Fill between pairs of nodes
    for (int i = 0; i < nodes - 1; i += 2) {
      int startX = nodeX[i];
      int endX = nodeX[i + 1];

      // Clip to screen
      if (startX < 0) startX = 0;
      if (endX >= getScreenWidth()) endX = getScreenWidth() - 1;

      // Draw horizontal line
      for (int x = startX; x <= endX; x++) {
        drawPixel(x, scanY, state);
      }
    }
  }

  free(nodeX);
}

// For performance measurement (using static to allow "const" methods)
static unsigned long start_ms = 0;

void GfxRenderer::clearScreen(const uint8_t color) const {
  start_ms = millis();
  if (_stripActive) {
    // Clear only the active band's scratch, not the shared framebuffer.
    memset(_stripBuf, color, static_cast<size_t>(panelWidthBytes) * _stripRows);
    return;
  }
  display.clearScreen(color);
}

void GfxRenderer::beginStripTarget(uint8_t* scratch, int stripY0, int stripRows) const {
  // Band is caller-guaranteed in-bounds (the reader's grayscale loop computes
  // it); assert catches future misuse in debug before it mis-renders or wraps
  // the downstream uint16_t cast in writeGrayscalePlaneStrip.
  assert(scratch != nullptr && stripRows > 0 && stripY0 >= 0 && stripY0 <= static_cast<int>(panelHeight) - stripRows);
  _stripBuf = scratch;
  _stripY0 = stripY0;
  _stripRows = stripRows;
  _stripActive = true;
}

void GfxRenderer::endStripTarget() const {
  _stripActive = false;
  _stripBuf = nullptr;
  _stripY0 = 0;
  _stripRows = 0;
}

bool GfxRenderer::glyphIntersectsStrip(int x0, int y0, int x1, int y1) const {
  if (!_stripActive) {
    return true;
  }
  // Rotate the two opposite bbox corners to physical coords. For 90-degree
  // orientations the physical bbox stays axis-aligned, so min/max of the two
  // rotated corners' Y bounds the glyph's physical y-extent.
  int ax, ay, bx, by;
  rotateCoordinates(orientation, x0, y0, &ax, &ay, panelWidth, panelHeight);
  rotateCoordinates(orientation, x1, y1, &bx, &by, panelWidth, panelHeight);
  const int minY = ay < by ? ay : by;
  const int maxY = ay > by ? ay : by;
  return !(maxY < _stripY0 || minY >= _stripY0 + _stripRows);
}

void GfxRenderer::invertScreen() const {
  for (uint32_t i = 0; i < frameBufferSize; i++) {
    frameBuffer[i] = ~frameBuffer[i];
  }
}

// [PWR-SAVE 2026-08-19] 推屏前钩子: 由 main.cpp 注册, 在每次向面板推送帧缓冲前调用(断电节能时先上电)。
static PanelPushHook g_panelPushHook = nullptr;

void GfxRenderer::setPanelPushHook(PanelPushHook hook) { g_panelPushHook = hook; }

void GfxRenderer::displayBuffer(const HalDisplay::RefreshMode refreshMode) const {
  if (g_panelPushHook) g_panelPushHook();  // [PWR-SAVE] 推屏前确保屏已上电(断电节能时此处置位上电)
  auto elapsed = millis() - start_ms;
  // [e39p1 无闪刷新 2026-08-03] e39p1 默认刷新（无论 FAST/FULL）都透传到 driver，由
  // Ssd1680Driver 选择 LUT_SOFT：不闪、无余影（强驱动基底 + WW 组不拉黑）、刷新较慢。
  // 不再周期性插 GC 全清（避免黑屏，用户明确不要那 1 次 GC 闪）。
  // 仅当调用方显式传 FULL/HALF 时 driver 才走 LUT_GC（黑闪强清，用于明确的清屏动作）。
  HalDisplay::RefreshMode mode = refreshMode;
  LOG_DBG("GFX", "Time = %lu ms from clearScreen to displayBuffer", elapsed);
  display.displayBuffer(mode, fadingFix);
}

void GfxRenderer::forceFullClearNext() const {
  // [e39p1 强制全清 2026-08-05] 透传到 HalDisplay → FreeInkDisplay（e39p1 单缓冲清 _prevFb + 强制 GC）。
  display.forceFullClearNext();
}

void GfxRenderer::forceSoftClearNext() const {
  // [2026-10-22 白刷] 透传到 HalDisplay → FreeInkDisplay::forceSoftClearNext()：
  //   下一次全清预约为白侧波形（过程整屏白闪不黑闪）。
  //   [2026-10-22 v2.1 生效] UC8279(e39p1) soft 预约真实走白刷(LUT_SOFT = LUT_GC 5 字节差,
  //   整屏白闪 ~600ms 过渡), 见 Uc8279Driver.cpp 表定义处注释。
  display.forceSoftClearNext();
}

void GfxRenderer::displayWindow(int logicalX, int logicalY, int logicalW, int logicalH) const {
  if (g_panelPushHook) g_panelPushHook();  // [PWR-SAVE] 推屏前确保屏已上电
  // [e39p1 无闪刷新 2026-08-03] 逻辑矩形 → 帧缓冲矩形（含 90° 旋转 + 字节对齐），
  // 再透传给 HalDisplay::displayWindow 走窗口化局部刷新。窗口内旧 RAM 写白 + DU(0xD7)
  // 重驱选中带：不闪、且每次都把该带从白基线重画 → 选中移动不累积残影。
  // 非 e39p1 或未对齐则回退全屏刷新，保证无回归。
  if (!BoardConfig::isE39P1()) {
    displayBuffer();  // 其它面板窗口化 GC 未验证，回退全屏刷新
    return;
  }
  AlignedMemRect r = screenRectToAlignedMemRect(orientation, logicalX, logicalY, logicalW, logicalH,
                                                 panelWidth, panelHeight);
  if (!r.valid) {
    displayBuffer();
    return;
  }
  // [诊断 2026-08-04] 打印逻辑窗口与其旋转对齐后的内存窗口,结合 Ssd1680 的 fbColumn 日志,
  // 可判断"合并窗口"在旋转后是否真的覆盖了旧/新选中行的全部物理列带(白影根因)。
  LOG_DBG("GFX", "displayWindow logical=(%d,%d,%d,%d) -> mem=(%d,%d,%d,%d) valid=%d",
          logicalX, logicalY, logicalW, logicalH, r.x, r.y, r.w, r.h, (int)r.valid);
  display.displayWindow(r.x, r.y, r.w, r.h, fadingFix);
}

void GfxRenderer::displayBufferAsync(const HalDisplay::RefreshMode refreshMode) const {
  if (g_panelPushHook) g_panelPushHook();  // [PWR-SAVE] 推屏前确保屏已上电
  // The async path has no turn-off-screen hook, which the sunlight fading fix
  // relies on; keep those users on the blocking path.
  if (fadingFix) {
    display.displayBuffer(refreshMode, fadingFix);
    return;
  }
  display.displayBufferAsync(refreshMode);
}

void GfxRenderer::waitRefreshComplete() const { display.waitRefreshComplete(); }

bool GfxRenderer::supportsAsyncRefresh() const { return !fadingFix && display.supportsAsyncRefresh(); }

size_t GfxRenderer::readFramebufferRegion(int x, int y, int w, int h, uint8_t* dst, size_t dstCapacity) const {
  if (dst == nullptr || w <= 0 || h <= 0) return 0;

  const AlignedMemRect mem = screenRectToAlignedMemRect(orientation, x, y, w, h, panelWidth, panelHeight);
  if (!mem.valid) return 0;

  const size_t rowBytes = mem.w / 8;  // exact: mem.w is a multiple of 8
  const size_t needed = rowBytes * mem.h;
  if (needed > dstCapacity) return 0;

  for (uint16_t row = 0; row < mem.h; ++row) {
    const uint8_t* srcRow = frameBuffer + (static_cast<uint32_t>(mem.y + row) * panelWidthBytes) + (mem.x / 8);
    uint8_t* dstRow = dst + (static_cast<size_t>(row) * rowBytes);
    memcpy(dstRow, srcRow, rowBytes);
  }
  return needed;
}

// [2026-10-23 toast 重叠修复] 加 const: 与 readFramebufferRegion 对称, 供 BaseTheme::drawPopup
//   在 const GfxRenderer& 上用 bg 快照精确还原上一个 popup 的背景区域(见 BaseTheme.cpp)。
// [2026-10-23 toast 重叠修复] 见 GfxRenderer.h: 与 read/writeFramebufferRegion 同一
//   screenRectToAlignedMemRect 对齐语义的精确字节数查询, 供快照缓冲按需分配。
size_t GfxRenderer::framebufferRegionBytes(int x, int y, int w, int h) const {
  if (w <= 0 || h <= 0) return 0;
  const AlignedMemRect mem = screenRectToAlignedMemRect(orientation, x, y, w, h, panelWidth, panelHeight);
  if (!mem.valid) return 0;
  return static_cast<size_t>(mem.w / 8) * static_cast<size_t>(mem.h);
}

void GfxRenderer::writeFramebufferRegion(int x, int y, int w, int h, const uint8_t* src) const {
  if (src == nullptr || w <= 0 || h <= 0) return;

  const AlignedMemRect mem = screenRectToAlignedMemRect(orientation, x, y, w, h, panelWidth, panelHeight);
  if (!mem.valid) return;

  const size_t rowBytes = mem.w / 8;  // exact: mem.w is a multiple of 8

  for (uint16_t row = 0; row < mem.h; ++row) {
    const uint8_t* srcRow = src + (static_cast<size_t>(row) * rowBytes);
    uint8_t* dstRow = frameBuffer + (static_cast<uint32_t>(mem.y + row) * panelWidthBytes) + (mem.x / 8);
    memcpy(dstRow, srcRow, rowBytes);
  }
}

// [2026-12-01 方案B] 截断缓存的跨任务互斥(文件级 static, C++11 魔法静态线程安全初始化)。
//   临界区内只做 12 槽线性比对/字符串赋值(数百字节级), 持锁微秒级, 不构成渲染瓶颈。
static std::mutex s_truncCacheMtx;

// 写入闸门: heap largest < 12KB 时不入缓存(退回现算慢路径), 与 wideCachePut 同规矩 ——
//   缓存是提速项不是功能项, 宁可慢也绝不在内存敏感期往堆里塞小块。
static constexpr size_t kTruncCacheHeapGateBytes = 12 * 1024;

// [2026-12-01 方案B·按界面开关] 截断缓存生命周期开关(设计见 GfxRenderer.h 注释)。
//   与 truncatedText 的查/写共用同一把互斥量: 释放数组的瞬间若渲染任务正在查/写,
//   双方在锁上串行, 已释放内存不可能被并发访问到, 无 UAF。
//   enable=true: 懒分配 12 槽数组(过 largest>=12KB 堆闸门, 不过闸则保持数组为空 =
//   缓存静默关闭, 只慢不崩; 本次会话不重试, 下次进界面重新判定)。
//   enable=false: 整块 delete[], 槽内 std::string 析构归还堆, 堆占用归零。
//   默认 false —— 开机零堆驻留, 仅宿主界面(SD 文件浏览页)生命周期内存在。
void GfxRenderer::setTruncCacheEnabled(const bool enabled) {
  std::lock_guard<std::mutex> lk(s_truncCacheMtx);
  if (enabled == truncCacheEnabled_) return;  // 幂等: 重复开/关无副作用
  truncCacheEnabled_ = enabled;
  if (!enabled) {
    delete[] truncCache_;  // 槽内字符串随之析构 → 堆占用归零
    truncCache_ = nullptr;
    return;
  }
  if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < kTruncCacheHeapGateBytes) {
    LOG_DBG("GFX", "trunc cache stays off: largest < %uKB", (unsigned)(kTruncCacheHeapGateBytes / 1024));
    return;  // 低水位不分配, 缓存静默关闭(truncCache_ 为空即不可用)
  }
  truncCache_ = new (std::nothrow) TruncCacheEntry[kTruncCacheSlots];
  if (truncCache_ == nullptr) {
    LOG_ERR("GFX", "trunc cache alloc failed");
  }
}

std::string GfxRenderer::truncatedText(const int fontId, const char* text, const int maxWidth,
                                       const EpdFontFamily::Style style) const {
  if (!text || maxWidth <= 0) return "";

  // [2026-12-01 方案B] 缓存查询: key = (字体代数, fontId, style, maxWidth, 原文全文)。
  //   换字体/字号走字体表 mutation → epoch 变化 → 全部旧条目 miss 作废, 无需逐条清理。
  const uint32_t nowMs = millis();
  {
    std::lock_guard<std::mutex> lk(s_truncCacheMtx);
    // [2026-12-01 方案B·按界面开关] 缓存本体懒分配且默认关闭: 未开启(SD 浏览页之外)或
    //   开启时堆闸门未过(数组为空) → 直接走下方现算路径, 行为与改动前完全一致。
    if (truncCacheEnabled_ && truncCache_ != nullptr) {
      for (size_t i = 0; i < kTruncCacheSlots; i++) {
        auto& e = truncCache_[i];
        if (e.lastUseMs != 0 && e.epoch == truncCacheEpoch_ && e.fontId == fontId &&
            e.style == static_cast<int>(style) && e.maxWidth == maxWidth &&
            e.text.compare(text) == 0) {
          e.lastUseMs = nowMs;  // LRU 触碰
          return e.result;
        }
      }
    }
  }

  std::string item = text;
  // U+2026 HORIZONTAL ELLIPSIS (UTF-8: 0xE2 0x80 0xA6)
  const char* ellipsis = "\xe2\x80\xa6";
  int textWidth = getTextWidth(fontId, item.c_str(), style);
  // [2026-12-01 方案B] 原文长度提前留存: fits 路径会 std::move(item), move 后 size() 不可靠,
  //   缓存长度闸门必须用 move 前的值。
  const size_t srcTextLen = item.size();

  std::string result;  // [2026-12-01 方案B] 统一出口: 算完走缓存写入后返回(原三处 return 语义不变)
  if (textWidth <= maxWidth) {
    // Text fits, return as is
    result = std::move(item);
  } else {
    // [2026-10-21 性能修复] 原实现 O(n²): while 每轮只删【一个】字符并整串重新测宽, 长标题
    //   (书名 n 可达 100~200 字符) 单行要测 n 次全串宽度; 列表一屏 9 行叠加后是渲染体大头
    //   (最近阅读列表渲染体实测 1531ms, 固有绘制仅 ~188ms)。
    //   改为: ① 预建 UTF-8 字符边界偏移表 O(n); ② 二分找"加省略号后宽度 < maxWidth"的最长前缀,
    //   只测 O(log n) 次(每次 O(n))。语义与原实现逐字节一致:
    //     - 全串能放下(<= maxWidth) → 原样返回(上方已处理);
    //     - 否则取最长前缀 P 使 width(P+…)<maxWidth(与原 while 的">=则删"取反一致);
    //     - 连空串+省略号都放不下 → 只返回省略号(与原 item.empty() 分支一致)。
    std::vector<size_t> charOffset;  // charOffset[i] = 第 i 个字符的字节起点; 末尾哨兵 = 全串长度
    charOffset.reserve(item.size() + 1);
    for (size_t pos = 0; pos < item.size();) {
      charOffset.push_back(pos);
      // UTF-8 首字节高位决定字符长度(1~4); 非法/截断序列按 1 字节推进防御
      const unsigned char c = static_cast<unsigned char>(item[pos]);
      size_t len = 1;
      if ((c & 0xE0u) == 0xC0) {
        len = 2;
      } else if ((c & 0xF0u) == 0xE0) {
        len = 3;
      } else if ((c & 0xF8u) == 0xF0) {
        len = 4;
      }
      if (pos + len > item.size()) len = 1;
      pos += len;
    }
    charOffset.push_back(item.size());

    // 作用: 判定"前缀 k 个字符 + 省略号"是否放得下(与原 while 条件 width>=maxWidth 取反一致)
    auto fitsWithEllipsis = [&](size_t k) -> bool {
      const std::string candidate = item.substr(0, charOffset[k]) + ellipsis;
      return getTextWidth(fontId, candidate.c_str(), style) < maxWidth;
    };

    if (!fitsWithEllipsis(0)) {
      result = std::string(ellipsis);  // 连"…"都放不下(极端小 maxWidth)
    } else {
      size_t lo = 0;
      size_t hi = charOffset.size() - 1;  // 上界 = 全串字符数(全串必不 fit, 故最终 k < hi)
      while (lo < hi) {
        const size_t mid = (lo + hi + 1) / 2;
        if (fitsWithEllipsis(mid)) {
          lo = mid;
        } else {
          hi = mid - 1;
        }
      }
      result = item.substr(0, charOffset[lo]) + ellipsis;
    }
  }

  // [2026-12-01 方案B] 缓存写入: 堆闸门(largest>=12KB) + 原文长度上限, 两条不满足就静默旁路。
  //   槽位选择: 空槽 / 跨代旧条目(epoch 不符)优先回收, 否则挤 LRU 最旧。
  if (truncCacheEnabled_ && truncCache_ != nullptr && srcTextLen <= kTruncCacheMaxTextBytes &&
      result.size() <= kTruncCacheMaxTextBytes &&
      heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= kTruncCacheHeapGateBytes) {
    std::lock_guard<std::mutex> lk(s_truncCacheMtx);
    TruncCacheEntry* slot = nullptr;
    TruncCacheEntry* oldest = &truncCache_[0];
    for (size_t i = 0; i < kTruncCacheSlots; i++) {
      auto& e = truncCache_[i];
      if (e.lastUseMs == 0 || e.epoch != truncCacheEpoch_) {  // 空槽或已跨代的旧条目, 优先回收
        slot = &e;
        break;
      }
      if (e.lastUseMs < oldest->lastUseMs) oldest = &e;
    }
    if (slot == nullptr) slot = oldest;
    slot->epoch = truncCacheEpoch_;
    slot->fontId = fontId;
    slot->style = static_cast<int>(style);
    slot->maxWidth = maxWidth;
    slot->text.assign(text);
    slot->result = result;
    slot->lastUseMs = nowMs;
  }
  return result;
}

// 作用: 扫描字符串, 若存在任一 CJK 可断行码点(中日韩表意文字/假名/谚文/全角标点等)返回 true。
//       供 wrappedText 判断是否对"超宽词"启用逐字断行——纯拉丁超长词仍走原截断逻辑, 避免跨语言拆词。
// 入参: s 待检测字符串(UTF-8)。
// 返回值: 含 CJK 可断行码点 -> true; 否则 false。
static bool containsCjkBreakable(const std::string& s) {
  const unsigned char* p = reinterpret_cast<const unsigned char*>(s.data());
  const unsigned char* end = p + s.size();
  while (p < end) {
    // 作用: utf8NextCodepoint(const unsigned char** string) -> uint32_t
    //       解析当前 UTF-8 码点并推进指针; 遇字符串结束返回 0。
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    if (utf8IsCjkBreakable(cp)) return true;
  }
  return false;
}

std::vector<std::string> GfxRenderer::wrappedText(const int fontId, const char* text, const int maxWidth,
                                                  const int maxLines, const EpdFontFamily::Style style) const {
  std::vector<std::string> lines;

  if (!text || maxWidth <= 0 || maxLines <= 0) return lines;

  std::string remaining = text;
  std::string currentLine;

  while (!remaining.empty()) {
    if (static_cast<int>(lines.size()) == maxLines - 1) {
      // Last available line: combine any word already started on this line with
      // the rest of the text, then let truncatedText fit it with an ellipsis.
      std::string lastContent = currentLine.empty() ? remaining : currentLine + " " + remaining;
      lines.push_back(truncatedText(fontId, lastContent.c_str(), maxWidth, style));
      return lines;
    }

    // Find next word
    size_t spacePos = remaining.find(' ');
    std::string word;

    if (spacePos == std::string::npos) {
      word = remaining;
      remaining.clear();
    } else {
      word = remaining.substr(0, spacePos);
      remaining.erase(0, spacePos + 1);
    }

    std::string testLine = currentLine.empty() ? word : currentLine + " " + word;

    if (getTextWidth(fontId, testLine.c_str(), style) <= maxWidth) {
      currentLine = testLine;
    } else {
      // 当前行 + 待排 word 已超宽, 必须在此断行。
      if (!currentLine.empty()) {
        // 先把已排满的当前行落定为一行, 后续 word 从新行起排。
        lines.push_back(currentLine);
        currentLine.clear();
      }
      // word 自身也超过一行宽度: 原逻辑对纯拉丁词直接截断加省略号(避免跨语言拆词);
      // 对含 CJK 可断行码点的"词"(典型为无空格整句中文)改为逐 UTF-8 码点断行, 填满每行。
      if (containsCjkBreakable(word)) {
        const auto sub = breakWordByChar(fontId, word, maxWidth, style);
        for (size_t k = 0; k < sub.size(); ++k) {
          if (static_cast<int>(lines.size()) == maxLines - 1) {
            // 末行: 把剩余子行合并后交给 truncatedText 截断加省略号(U+2026), 不换行避免溢出。
            std::string tail = sub[k];
            for (size_t j = k + 1; j < sub.size(); ++j) tail += sub[j];
            lines.push_back(truncatedText(fontId, tail.c_str(), maxWidth, style));
            return lines;
          }
          if (!currentLine.empty()) {
            lines.push_back(currentLine);
            currentLine.clear();
            if (static_cast<int>(lines.size()) >= maxLines) return lines;
          }
          currentLine = sub[k];
        }
      } else {
        // 纯拉丁超长词: 保持原行为——整词截断并停止, 避免跨语言拆词规则。
        lines.push_back(truncatedText(fontId, word.c_str(), maxWidth, style));
        return lines;
      }
    }
  }

  if (!currentLine.empty() && static_cast<int>(lines.size()) < maxLines) {
    lines.push_back(currentLine);
  }

  return lines;
}

std::vector<std::string> GfxRenderer::breakWordByChar(const int fontId, const std::string& word,
                                                      const int maxWidth, const EpdFontFamily::Style style) const {
  // 【作用】将不含 ASCII 空格的"超宽词"(典型为整段无空格中文)按 UTF-8 码点逐字断行。
  //        逐码点累计宽度, 一旦再加一个码点会超过 maxWidth 就把已累计部分作为完整行落定,
  //        剩余码点继续下一行。每行宽度均 <= maxWidth 且不做省略号截断(截断由调用方在末行处理)。
  // 【入参】fontId 字体 id; word 待断行文本(约定内部无空格); maxWidth 行宽上限(px); style 字形样式。
  // 【返回值】多行字符串(每个元素是一行, 均不超 maxWidth); word 为空或 maxWidth<=0 时返回空。
  std::vector<std::string> out;
  if (word.empty() || maxWidth <= 0) return out;

  std::string line;
  const unsigned char* p = reinterpret_cast<const unsigned char*>(word.data());
  const unsigned char* end = p + word.size();
  while (p < end) {
    const unsigned char* segStart = p;
    // 作用: utf8NextCodepoint(const unsigned char** string) -> uint32_t
    //       解析一个 UTF-8 码点并推进指针; 遇字符串结束返回 0(防止从多字节序列中间切断)。
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    const std::string ch(segStart, p);  // 当前码点的原始 UTF-8 字节(可能多字节)
    const std::string test = line + ch;
    if (!line.empty() && getTextWidth(fontId, test.c_str(), style) > maxWidth) {
      out.push_back(line);  // 当前行已满, 落定为一行
      line = ch;            // 新行从当前码点起
    } else {
      line = test;
    }
  }
  if (!line.empty()) out.push_back(line);
  return out;
}

// Note: Internal driver treats screen in command orientation; this library exposes a logical orientation
int GfxRenderer::getScreenWidth() const {
  switch (orientation) {
    case Portrait:
    case PortraitInverted:
      // 480px wide in portrait logical coordinates
      return panelHeight;
    case LandscapeClockwise:
    case LandscapeCounterClockwise:
      // 800px wide in landscape logical coordinates
      return panelWidth;
  }
  return panelHeight;
}

int GfxRenderer::getScreenHeight() const {
  switch (orientation) {
    case Portrait:
    case PortraitInverted:
      // 800px tall in portrait logical coordinates
      return panelWidth;
    case LandscapeClockwise:
    case LandscapeCounterClockwise:
      // 480px tall in landscape logical coordinates
      return panelHeight;
  }
  return panelWidth;
}

void GfxRenderer::tapToLogical(float nx, float ny, int& outX, int& outY) const {
  int phyX = static_cast<int>(nx * panelWidth);
  int phyY = static_cast<int>(ny * panelHeight);
  if (phyX < 0) phyX = 0;
  if (phyX > panelWidth - 1) phyX = panelWidth - 1;
  if (phyY < 0) phyY = 0;
  if (phyY > panelHeight - 1) phyY = panelHeight - 1;

  switch (orientation) {
    case Portrait:
      outX = panelHeight - 1 - phyY;
      outY = phyX;
      break;
    case PortraitInverted:
      outX = phyY;
      outY = panelWidth - 1 - phyX;
      break;
    case LandscapeClockwise:
      outX = panelWidth - 1 - phyX;
      outY = panelHeight - 1 - phyY;
      break;
    case LandscapeCounterClockwise:
    default:
      outX = phyX;
      outY = phyY;
      break;
  }
}

// Translate a logical rect through rotateCoordinates and take the bounding
// box of its four corners on the physical panel. Output coords are inclusive
// and clamped. Returns false if the rect ends up fully off-panel.
static bool logicalRectToPhysicalBounds(GfxRenderer::Orientation orientation, int lx, int ly, int lw, int lh,
                                        uint16_t panelWidth, uint16_t panelHeight, int* outX0, int* outY0, int* outX1,
                                        int* outY1) {
  if (lw <= 0 || lh <= 0) return false;
  int minX = INT32_MAX;
  int minY = INT32_MAX;
  int maxX = INT32_MIN;
  int maxY = INT32_MIN;
  const int corners[4][2] = {{lx, ly}, {lx + lw - 1, ly}, {lx, ly + lh - 1}, {lx + lw - 1, ly + lh - 1}};
  for (auto& c : corners) {
    int phyX;
    int phyY;
    rotateCoordinates(orientation, c[0], c[1], &phyX, &phyY, panelWidth, panelHeight);
    if (phyX < minX) minX = phyX;
    if (phyY < minY) minY = phyY;
    if (phyX > maxX) maxX = phyX;
    if (phyY > maxY) maxY = phyY;
  }
  if (minX < 0) minX = 0;
  if (minY < 0) minY = 0;
  if (maxX >= panelWidth) maxX = panelWidth - 1;
  if (maxY >= panelHeight) maxY = panelHeight - 1;
  if (minX > maxX || minY > maxY) return false;
  *outX0 = minX;
  *outY0 = minY;
  *outX1 = maxX;
  *outY1 = maxY;
  return true;
}

size_t GfxRenderer::getRegionByteSize(int lx, int ly, int lw, int lh) const {
  int x0, y0, x1, y1;
  if (!logicalRectToPhysicalBounds(orientation, lx, ly, lw, lh, panelWidth, panelHeight, &x0, &y0, &x1, &y1)) {
    return 0;
  }
  // x bounds are in pixels; widen to byte boundaries on either side so per-row
  // memcpy stays byte-aligned even when the logical rect doesn't.
  const int byteX0 = x0 / 8;
  const int byteX1 = x1 / 8;
  const int bytesPerRow = byteX1 - byteX0 + 1;
  const int rowCount = y1 - y0 + 1;
  return static_cast<size_t>(bytesPerRow) * static_cast<size_t>(rowCount);
}

bool GfxRenderer::copyRegionToBuffer(int lx, int ly, int lw, int lh, uint8_t* buf, size_t bufSize) const {
  int x0, y0, x1, y1;
  if (!logicalRectToPhysicalBounds(orientation, lx, ly, lw, lh, panelWidth, panelHeight, &x0, &y0, &x1, &y1)) {
    return false;
  }
  const int byteX0 = x0 / 8;
  const int byteX1 = x1 / 8;
  const int bytesPerRow = byteX1 - byteX0 + 1;
  const int rowCount = y1 - y0 + 1;
  const size_t needed = static_cast<size_t>(bytesPerRow) * static_cast<size_t>(rowCount);
  if (bufSize < needed || !frameBuffer || !buf) return false;
  for (int row = 0; row < rowCount; row++) {
    const uint8_t* src = frameBuffer + (y0 + row) * panelWidthBytes + byteX0;
    memcpy(buf + row * bytesPerRow, src, bytesPerRow);
  }
  return true;
}

bool GfxRenderer::copyBufferToRegion(int lx, int ly, int lw, int lh, const uint8_t* buf, size_t bufSize) const {
  int x0, y0, x1, y1;
  if (!logicalRectToPhysicalBounds(orientation, lx, ly, lw, lh, panelWidth, panelHeight, &x0, &y0, &x1, &y1)) {
    return false;
  }
  const int byteX0 = x0 / 8;
  const int byteX1 = x1 / 8;
  const int bytesPerRow = byteX1 - byteX0 + 1;
  const int rowCount = y1 - y0 + 1;
  const size_t needed = static_cast<size_t>(bytesPerRow) * static_cast<size_t>(rowCount);
  if (bufSize < needed || !frameBuffer || !buf) return false;
  for (int row = 0; row < rowCount; row++) {
    uint8_t* dst = frameBuffer + (y0 + row) * panelWidthBytes + byteX0;
    memcpy(dst, buf + row * bytesPerRow, bytesPerRow);
  }
  return true;
}

int GfxRenderer::getSpaceWidth(const int fontId, const EpdFontFamily::Style style) const {
  // Advance table fast-path for SD card fonts during layout
  auto sdIt = sdCardFonts_.find(fontId);
  if (sdIt != sdCardFonts_.end() && sdIt->second->hasAdvanceTable()) {
    const uint8_t resolvedStyle = resolveSdCardStyle(*sdIt->second, style);
    return fp4::toPixel(sdIt->second->getAdvance(' ', resolvedStyle));
  }

  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  const EpdGlyph* spaceGlyph = fontIt->second.getGlyph(' ', style);
  return spaceGlyph ? fp4::toPixel(spaceGlyph->advanceX) : 0;  // snap 12.4 fixed-point to nearest pixel
}

int GfxRenderer::getSpaceAdvance(const int fontId, const uint32_t leftCp, const uint32_t rightCp,
                                 const EpdFontFamily::Style style) const {
  // Advance table fast-path for SD card fonts during layout.
  // Kern data is not loaded during layout (consistent with previous metadataOnly behavior),
  // so we return just the space advance without kerning.
  auto sdIt = sdCardFonts_.find(fontId);
  if (sdIt != sdCardFonts_.end() && sdIt->second->hasAdvanceTable()) {
    const uint8_t resolvedStyle = resolveSdCardStyle(*sdIt->second, style);
    return fp4::toPixel(sdIt->second->getAdvance(' ', resolvedStyle));
  }

  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) return 0;
  const auto& font = fontIt->second;
  const EpdGlyph* spaceGlyph = font.getGlyph(' ', style);
  const int32_t spaceAdvanceFP = spaceGlyph ? static_cast<int32_t>(spaceGlyph->advanceX) : 0;
  // Combine space advance + flanking kern into one fixed-point sum before snapping.
  // Snapping the combined value avoids the +/-1 px error from snapping each component separately.
  const int32_t kernFP = static_cast<int32_t>(font.getKerning(leftCp, ' ', style)) +
                         static_cast<int32_t>(font.getKerning(' ', rightCp, style));
  return fp4::toPixel(spaceAdvanceFP + kernFP);
}

int GfxRenderer::getKerning(const int fontId, const uint32_t leftCp, const uint32_t rightCp,
                            const EpdFontFamily::Style style) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) return 0;
  const int kernFP = fontIt->second.getKerning(leftCp, rightCp, style);  // 4.4 fixed-point
  return fp4::toPixel(kernFP);                                           // snap 4.4 fixed-point to nearest pixel
}

int GfxRenderer::getTextAdvanceX(const int fontId, const char* text, EpdFontFamily::Style style) const {
  // Match the font drawText would use for CJK-bearing strings (see resolveTextFontId).
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  // Measure the exact codepoint stream drawText renders: bidi-reordered and
  // Arabic-shaped (contextual presentation forms, Lam-Alef collapse).
  // Measuring the raw logical text counts the Alef a ligature absorbs and
  // uses base-letter advances instead of presentation-form advances, so RTL
  // lines come out wider than they draw — uneven word gaps and a ragged
  // right margin.
  std::string visual;
  text = resolveVisualText(text, visual, BidiUtils::BidiBaseDir::AUTO);

  // Advance fast-path for SD card fonts during layout.
  // No kerning/ligature lookup — consistent with previous metadataOnly behavior
  // where kern/lig data was not loaded.
  auto sdIt = sdCardFonts_.find(resolvedFontId);
  // [2026-10-13 方向A] 布局测量进入测量态: 本字体后续 getGlyph 兜底(onGlyphMiss)只取 advanceX、
  //   不拉位图, 减压索引构建期堆。绘制路径(drawText)不置位, 始终拉位图。每处 return 前清除。
  if (sdIt != sdCardFonts_.end()) sdIt->second->setMeasureMode(true);
  if (sdIt != sdCardFonts_.end()) {
    // [2026-11-10 方案A·恒路径] SD 字体【恒走本路径】, 不再以 hasAdvanceTable() 为门。
    //   旧实现"表可用→快路径(fp4 求和、最后取整一次), 表缺失/超限/堆分配失败→通用路径
    //   (kern+逐字取整)" —— 两条路径每行宽度差 1~几 px, 贪心断行在边界情形翻 1 字;
    //   而 advance 缓存文件(/.aireader/fontadv/<hash>.bin, SdCardFont.cpp:1601 退出阅读器
    //   落盘)在会话间有无/成败会漂移: 表只缓存本次会话用到的字, >768 条即 load 失败
    //   (SdCardFont.h:361 ADVANCE_CACHE_LIMIT=768; SdCardFont.cpp:1717 sz>LIMIT 直接 return false),
    //   堆紧张时 new(nothrow) 也可能失败(SdCardFont.cpp:1725) → 同一本书同一行在不同会话
    //   差 1~2 字(2026-11-10 用户实机复现, TXT 排版漂移根因)。
    //   累加语义同步对齐 drawText: drawText 每步 = fp4::toPixel(prevAdvanceFP + kern)
    //   逐字取整推进(GfxRenderer.cpp:811-814), SD 字体无 kern 数据 → kern 恒 0, 步长即
    //   toPixel(advance); 组合标记零推进叠加(drawText:794); 缺字按 advanceY 方格推进
    //   (drawText:826-829)。测量逐像素复刻绘制 → 排版只由 (内容, 字体, 设置) 决定,
    //   与 advance 缓存状态彻底无关。
    //   advance 表降级为【纯加速器】: 命中省 SD 读; miss/表缺失逐字 getGlyph(测量态只取
    //   advanceX 不拉位图), 数值与表同源(都来自字体元数据 advanceX), 结果一致。
    //   注: 旧实现组合标记若表中有非零 advance 会被计入宽度(与 drawText 零推进相悖), 本版
    //   一并对齐为跳过 —— 中文正文几乎不含组合标记, 行为变化仅影响罕见的带标音文字。
    int widthPx = 0;
    const bool isSupSub = (style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0;
    const uint8_t styleIdx = resolveSdCardStyle(*sdIt->second, style);
    const auto fontIt = fontMap.find(resolvedFontId);
    if (fontIt == fontMap.end()) {
      LOG_ERR("GFX", "Font %d not found", resolvedFontId);
      sdIt->second->setMeasureMode(false);
      return 0;
    }
    const auto& font = fontIt->second;
    // 缺字方格宽 = 字体 advanceY 的 12.4 定点(drawText:826-829 同源, 二者一致)。
    const EpdFontData* advFb = font.getData(style);
    const int32_t nullAdvanceFP = advFb ? fp4::fromPixel(static_cast<int>(advFb->advanceY)) : 0;
    // 逐字步长完全复刻 drawText:786-852(测量 = 绘制去掉 renderCharImpl):
    //   组合标记零推进(794) → 连字替换(806) → kern+上字advance 合并取整(811-814) →
    //   getGlyph 回退(818-819) → 缺字方格(826-829) → 上下标减半(832-837) → 末字 flush。
    //   与下方通用路径唯一差别: 先查 advance 表加速器, 命中免 SD 读; miss 落 getGlyph
    //   (测量态只取 advanceX), 数值同源(都来自字体元数据), 结果一致。
    uint32_t cp = 0;
    uint32_t prevCp = 0;
    int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: 上字形 advance(已含上下标减半), 下一步与 kern 合并取整
    while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text)))) {
      // 组合标记/RTL 元音符号: drawText 零推进叠加(drawText:794), 测量同步跳过。
      if (utf8IsCombiningMark(cp) || BidiUtils::isTransparentMark(cp)) {
        continue;
      }
      cp = font.applyLigatures(cp, text, style);  // drawText:806 连字替换(fi/fl 等); 表按原码点缓存, 连字码点 miss 后落 getGlyph
      // 差分取整: 上字形 advance + 本步 kern 合并后一次 toPixel(drawText:811-814)。
      //   SD 字体布局期 kern 表通常未载入 → 恒 0; 若已载入则测量与绘制同源, 天然对齐。
      if (prevCp != 0) {
        const auto kernFP = font.getKerning(prevCp, cp, style);  // 4.4 fixed-point kern
        widthPx += fp4::toPixel(prevAdvanceFP + kernFP);
      }
      // 本字形 advance: 先查 advance 表加速器, miss 落 getGlyph 兜底; 缺字按方格宽推进。
      int32_t advFP = sdIt->second->getAdvance(cp, styleIdx);
      if (advFP == 0) {
        const EpdFontFamily* glyphProvider = &font;  // drawText:818-819 同款回退(ASCII 缺字落回退拉丁字体字宽)
        const EpdGlyph* glyph = font.getGlyph(cp, style, glyphProvider);
        advFP = glyph ? glyph->advanceX : nullAdvanceFP;
      }
      prevAdvanceFP = isSupSub ? (advFP + 1) / 2 : advFP;  // drawText:832-837 上下标 advance 减半
      prevCp = cp;
    }
    widthPx += fp4::toPixel(prevAdvanceFP);  // 末字形 advance flush(drawText 里体现为最后一次游标推进)
    sdIt->second->setMeasureMode(false);
    return widthPx;
  }

  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    if (sdIt != sdCardFonts_.end()) sdIt->second->setMeasureMode(false);
    return 0;
  }

  uint32_t cp;
  uint32_t prevCp = 0;
  int widthPx = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance + next kern for snap
  const auto& font = fontIt->second;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text)))) {
    // RTL vowel marks (niqqud/harakat) are zero-advance overlays in drawText — no width.
    if (BidiUtils::isTransparentMark(cp)) {
      continue;
    }
    if (utf8IsCombiningMark(cp)) {
      continue;
    }
    cp = font.applyLigatures(cp, text, style);

    // Differential rounding: snap (previous advance + current kern) together,
    // matching drawText so measurement and rendering agree exactly.
    if (prevCp != 0) {
      const auto kernFP = font.getKerning(prevCp, cp, style);  // 4.4 fixed-point kern
      widthPx += fp4::toPixel(prevAdvanceFP + kernFP);         // snap 12.4 fixed-point to nearest pixel
    }

    // 用带回退的 getGlyph: 中文串里 ASCII/数字会落到回退拉丁字体, 拿到的字形宽度与渲染一致,
    // 保证测量宽度与渲染严格对齐(否则文件名排版会错位/重叠)。
    const EpdFontFamily* glyphProvider = &font;
    const EpdGlyph* glyph = font.getGlyph(cp, style, glyphProvider);
    // 缺字时仍计入一个字格宽, 使测量宽度与渲染一致(tofu 方块占据对应宽度)。
    {
      const EpdFontData* advFb = font.getData(style);
      const int32_t nullAdvanceFP = advFb ? fp4::fromPixel(static_cast<int>(advFb->advanceY)) : 0;
      prevAdvanceFP = glyph ? glyph->advanceX : nullAdvanceFP;
    }
    if ((style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0) {
      prevAdvanceFP = (prevAdvanceFP + 1) / 2;
    }
    prevCp = cp;
  }
  widthPx += fp4::toPixel(prevAdvanceFP);  // final glyph's advance
  if (sdIt != sdCardFonts_.end()) sdIt->second->setMeasureMode(false);
  return widthPx;
}

int GfxRenderer::getFontAscenderSize(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  return fontIt->second.getData(EpdFontFamily::REGULAR)->ascender;
}

// [2026-11-26] 字形墨迹盒高: 基线以上(ascender) + 基线以下降部(|descender|)。
//   字体数据里 descender 是负值, 故用 ascender - descender。与 getLineHeight(=advanceY,
//   行距)语义不同: 后者只用于排版行距, 不能用来判断"这行字的底边在哪"。
int GfxRenderer::getFontInkHeight(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  const auto* data = fontIt->second.getData(EpdFontFamily::REGULAR);
  return data->ascender - data->descender;
}

int GfxRenderer::getLineHeight(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  return fontIt->second.getData(EpdFontFamily::REGULAR)->advanceY;
}

int GfxRenderer::getLineHeight(const int fontId, const float compression) const {
  return static_cast<int>(getLineHeight(fontId) * compression + 0.5f);
}

int GfxRenderer::getTextHeight(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }
  return fontIt->second.getData(EpdFontFamily::REGULAR)->ascender;
}

void GfxRenderer::drawTextRotated90CW(const int fontId, const int x, const int y, const char* text, const bool black,
                                      const EpdFontFamily::Style style) const {
  // Cannot draw a NULL / empty string
  if (text == nullptr || *text == '\0') {
    return;
  }

  // Route CJK-bearing strings to the fallback font (see resolveTextFontId).
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return;
  }

  const auto& font = fontIt->second;

  int lastBaseY = y;
  int lastBaseLeft = 0;
  int lastBaseWidth = 0;
  int lastBaseTop = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance + next kern for snap

  uint32_t cp;
  uint32_t prevCp = 0;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text)))) {
    // RTL vowel marks (Hebrew niqqud, Arabic harakat) ride the combining-mark
    // path: zero-advance overlays on the preceding base glyph (applyBidiVisual
    // emits base-then-marks per UAX#9 L3). anchorFor pins position-sensitive
    // niqqud (dagesh, shin/sin dots, holam) to their spot on the base; other
    // marks stay centered, raised above the base or (kasra) at their
    // font-native position. Fonts without their glyphs — the built-ins — miss
    // the getGlyph lookup and skip them, as before.
    if (utf8IsCombiningMark(cp) || BidiUtils::isTransparentMark(cp)) {
      const EpdGlyph* combiningGlyph = font.getGlyph(cp, style);
      if (!combiningGlyph) continue;
      const auto anchor = combiningMark::anchorFor(cp);
      const int raiseBy =
          combiningMark::raiseAboveBase(anchor, combiningGlyph->top, combiningGlyph->height, lastBaseTop);
      const int combiningX = x - raiseBy;
      const int combiningY = combiningMark::anchorOverRotated90CW(anchor, lastBaseY, lastBaseLeft, lastBaseWidth,
                                                                  combiningGlyph->left, combiningGlyph->width);
      renderCharImpl<TextRotation::Rotated90CW>(*this, renderMode, font, cp, combiningX, combiningY, black, style);
      continue;
    }

    cp = font.applyLigatures(cp, text, style);

    // Differential rounding: snap (previous advance + current kern) as one unit,
    // subtracting for the rotated coordinate direction.
    if (prevCp != 0) {
      const auto kernFP = font.getKerning(prevCp, cp, style);  // 4.4 fixed-point kern
      lastBaseY -= fp4::toPixel(prevAdvanceFP + kernFP);       // snap 12.4 fixed-point to nearest pixel
    }

    // 用带回退的 getGlyph: 中文串里 ASCII/数字会落到回退拉丁字体, glyph 拿到的是回退字体的字形
    // (advanceX 即拉丁字体的字宽), 后续渲染与推进宽度都据此算, 不会错位。
    const EpdFontFamily* glyphProvider = &font;
    const EpdGlyph* glyph = font.getGlyph(cp, style, glyphProvider);

    lastBaseLeft = glyph ? glyph->left : 0;
    lastBaseWidth = glyph ? glyph->width : 0;
    lastBaseTop = glyph ? glyph->top : 0;
    // 缺字(null glyph)时仍要前进一个字格宽度(=字体 advanceY 的 12.4 定点),
    // 否则后续文字会叠在该 tofu 方块上。方块宽也取 advanceY(见 renderCharImpl), 二者一致。
    {
      const EpdFontData* advFb = font.getData(style);
      const int32_t nullAdvanceFP = advFb ? fp4::fromPixel(static_cast<int>(advFb->advanceY)) : 0;
      prevAdvanceFP = glyph ? glyph->advanceX : nullAdvanceFP;  // 12.4 fixed-point
    }

    renderCharImpl<TextRotation::Rotated90CW>(*this, renderMode, font, cp, x, lastBaseY, black, style);
    prevCp = cp;
  }
}

uint8_t* GfxRenderer::getFrameBuffer() const { return frameBuffer; }

size_t GfxRenderer::getBufferSize() const { return frameBufferSize; }

// unused
// void GfxRenderer::grayscaleRevert() const { display.grayscaleRevert(); }

void GfxRenderer::displayGrayscaleBase(HalDisplay::RefreshMode fallback) const {
  if (g_panelPushHook) g_panelPushHook();  // [PWR-SAVE] 推屏前确保屏已上电
  display.displayGrayscaleBase(fallback, fadingFix);
}

void GfxRenderer::preconditionGrayscale() const { display.preconditionGrayscale(); }

void GfxRenderer::preconditionGrayscale(int x, int y, int w, int h) const {
  if (w <= 0 || h <= 0) return;
  // Rotate the logical rect's opposite corners to physical panel coords; the
  // physical bbox stays axis-aligned for all four orientations.
  int ax, ay, bx, by;
  rotateCoordinates(orientation, x, y, &ax, &ay, panelWidth, panelHeight);
  rotateCoordinates(orientation, x + w - 1, y + h - 1, &bx, &by, panelWidth, panelHeight);
  int x0 = ax < bx ? ax : bx, x1 = ax > bx ? ax : bx;
  int y0 = ay < by ? ay : by, y1 = ay > by ? ay : by;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 >= panelWidth) x1 = panelWidth - 1;
  if (y1 >= panelHeight) y1 = panelHeight - 1;
  if (x1 < x0 || y1 < y0) return;
  display.preconditionGrayscale(static_cast<uint16_t>(x0), static_cast<uint16_t>(y0),
                                static_cast<uint16_t>(x1 - x0 + 1), static_cast<uint16_t>(y1 - y0 + 1));
}

void GfxRenderer::copyGrayscaleLsbBuffers() const { display.copyGrayscaleLsbBuffers(frameBuffer); }

void GfxRenderer::copyGrayscaleMsbBuffers() const { display.copyGrayscaleMsbBuffers(frameBuffer); }

void GfxRenderer::displayGrayBuffer() const {
  if (g_panelPushHook) g_panelPushHook();  // [PWR-SAVE] 推屏前确保屏已上电
  display.displayGrayBuffer(fadingFix);
}

void GfxRenderer::writeGrayscalePlaneStrip(bool lsbPlane, const uint8_t* scratch, int yStart, int numRows) const {
  // Guard the uint16_t casts below: a negative would wrap to a huge length.
  assert(yStart >= 0 && numRows > 0 && yStart <= static_cast<int>(panelHeight) - numRows);
  display.writeGrayscalePlaneStrip(lsbPlane, scratch, static_cast<uint16_t>(yStart), static_cast<uint16_t>(numRows));
}

bool GfxRenderer::supportsStripGrayscale() const { return display.supportsStripGrayscale(); }
bool GfxRenderer::supportsGrayscale() const { return display.supportsGrayscale(); }

void GfxRenderer::freeBwBufferChunks() {
  for (auto& bwBufferChunk : bwBufferChunks) {
    if (bwBufferChunk) {
      free(bwBufferChunk);
      bwBufferChunk = nullptr;
    }
  }
}

/**
 * This should be called before grayscale buffers are populated.
 * A `restoreBwBuffer` call should always follow the grayscale render if this method was called.
 * Uses chunked allocation to avoid needing 48KB of contiguous memory.
 * Returns true if buffer was stored successfully, false if allocation failed.
 */
bool GfxRenderer::storeBwBuffer() {
  // Allocate and copy each chunk
  for (size_t i = 0; i < bwBufferChunks.size(); i++) {
    // Check if any chunks are already allocated
    if (bwBufferChunks[i]) {
      LOG_ERR("GFX", "!! BW buffer chunk %zu already stored - this is likely a bug, freeing chunk", i);
      free(bwBufferChunks[i]);
      bwBufferChunks[i] = nullptr;
    }

    const size_t offset = i * BW_BUFFER_CHUNK_SIZE;
    const size_t chunkSize = std::min(BW_BUFFER_CHUNK_SIZE, static_cast<size_t>(frameBufferSize - offset));
    bwBufferChunks[i] = static_cast<uint8_t*>(malloc(chunkSize));

    if (!bwBufferChunks[i]) {
      LOG_ERR("GFX", "!! Failed to allocate BW buffer chunk %zu (%zu bytes)", i, chunkSize);
      // Free previously allocated chunks
      freeBwBufferChunks();
      return false;
    }

    memcpy(bwBufferChunks[i], frameBuffer + offset, chunkSize);
  }

  LOG_DBG("GFX", "Stored BW buffer in %zu chunks (%zu bytes each)", bwBufferChunks.size(), BW_BUFFER_CHUNK_SIZE);
  return true;
}

/**
 * This can only be called if `storeBwBuffer` was called prior to the grayscale render.
 * It should be called to restore the BW buffer state after grayscale rendering is complete.
 * Uses chunked restoration to match chunked storage.
 */
void GfxRenderer::restoreBwBuffer() {
  // Check if all chunks are allocated
  bool missingChunks = false;
  for (const auto& bwBufferChunk : bwBufferChunks) {
    if (!bwBufferChunk) {
      missingChunks = true;
      break;
    }
  }

  if (missingChunks) {
    freeBwBufferChunks();
    return;
  }

  for (size_t i = 0; i < bwBufferChunks.size(); i++) {
    const size_t offset = i * BW_BUFFER_CHUNK_SIZE;
    const size_t chunkSize = std::min(BW_BUFFER_CHUNK_SIZE, static_cast<size_t>(frameBufferSize - offset));
    memcpy(frameBuffer + offset, bwBufferChunks[i], chunkSize);
  }

  display.cleanupGrayscaleBuffers(frameBuffer);

  freeBwBufferChunks();
  LOG_DBG("GFX", "Restored and freed BW buffer chunks");
}

/**
 * Cleanup grayscale buffers using the current frame buffer.
 * Use this when BW buffer was re-rendered instead of stored/restored.
 */
void GfxRenderer::cleanupGrayscaleWithFrameBuffer() const {
  if (frameBuffer) {
    display.cleanupGrayscaleBuffers(frameBuffer);
  }
}

void GfxRenderer::getOrientedViewableTRBL(int* outTop, int* outRight, int* outBottom, int* outLeft) const {
  switch (orientation) {
    case Portrait:
      *outTop = VIEWABLE_MARGIN_TOP;
      *outRight = VIEWABLE_MARGIN_RIGHT;
      *outBottom = VIEWABLE_MARGIN_BOTTOM;
      *outLeft = VIEWABLE_MARGIN_LEFT;
      break;
    case LandscapeClockwise:
      *outTop = VIEWABLE_MARGIN_LEFT;
      *outRight = VIEWABLE_MARGIN_TOP;
      *outBottom = VIEWABLE_MARGIN_RIGHT;
      *outLeft = VIEWABLE_MARGIN_BOTTOM;
      break;
    case PortraitInverted:
      *outTop = VIEWABLE_MARGIN_BOTTOM;
      *outRight = VIEWABLE_MARGIN_LEFT;
      *outBottom = VIEWABLE_MARGIN_TOP;
      *outLeft = VIEWABLE_MARGIN_RIGHT;
      break;
    case LandscapeCounterClockwise:
      *outTop = VIEWABLE_MARGIN_RIGHT;
      *outRight = VIEWABLE_MARGIN_BOTTOM;
      *outBottom = VIEWABLE_MARGIN_LEFT;
      *outLeft = VIEWABLE_MARGIN_TOP;
      break;
  }
}
