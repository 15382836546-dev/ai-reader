#pragma once

#include <cstddef>  // size_t: MINI_RETAIN_* 地板常量与 resetStyleMiniData 默认参数(2026-10-27 方案A)
#include <cstdint>
#include <atomic>   // [2026-11-27 测宽二级缓存] WideEntry 的 tag/payload 跨任务读写用原子序
#include <string>
#include <vector>

#include <HalStorage.h>  // [2026-10-21 冷装载提速] HalFile —— overflow 常驻只读句柄成员

#include "EpdFont.h"
#include "EpdFontData.h"

// On-disk binary format version for .cpfont files. Defined as a preprocessor
// macro (rather than a constexpr) so it can be stringified into the SD-fonts
// release URL — see FONT_MANIFEST_URL in FontDownloadActivity.h. No integer
// suffix because stringification would include it (e.g. `4U` → `"4U"`).
//
// The canonical version for the build tooling lives in
// lib/EpdFont/scripts/cpfont_version.py. This firmware-side copy must be
// bumped manually when the firmware is updated to support a new format.
// Reader enforcement: SdCardFont::load().
#define CPFONT_VERSION 4

class SdCardFont {
 public:
  static constexpr uint16_t MAX_PAGE_GLYPHS = 512;
  static constexpr uint8_t MAX_STYLES = 4;

  SdCardFont() = default;
  ~SdCardFont();
  // Owns raw buffers freed in dtor — no shallow-copy semantics. Make any
  // accidental pass-by-value or move a compile-time error.
  SdCardFont(const SdCardFont&) = delete;
  SdCardFont& operator=(const SdCardFont&) = delete;
  SdCardFont(SdCardFont&&) = delete;
  SdCardFont& operator=(SdCardFont&&) = delete;

  // Load .cpfont file: reads header + intervals into RAM, records file layout offsets.
  // Supports v4 (multi-style) format.
  // Returns true on success.
  bool load(const char* path);

  // [UI-only 轻量缓存·2026-11-24] 把本实例的 advance 缓存容量降到 limit 条, 并让 load()
  //   跳过 advance 缓存的 SD 恢复。必须在 load() 之前调用, 否则不生效。
  //   背景(真机实测): 传书/扫码/设置页的 catch-up 只装 14pt 一个实例, 但 [SDFCATCHUP]
  //   post-font 打点显示单实例吃 15,120B —— 大头是 advance 固定表(容量 = ADVANCE_CACHE_LIMIT)
  //   + merge scratch(共 12,288B), 那是给【阅读器长文本排版】用的。这些页面只画
  //   ~95 个 ASCII + 几十个 UI 文案用字, 192 条足够; 超出容量走慢路径(SD 按字读)
  //   只是慢一点, 不崩。192×8×2 = 3,072B, 单实例总占用 15.1KB → ≈6KB。
  void setLightAdvanceCache(uint32_t limit) { advanceCacheLimit_ = limit; }

  // Load one size section out of a .font bundle (multi-size container produced
  // by tools/make_cpfont_bundle.py). Bundle layout: 16-byte header (magic
  // "CPBUNDLE" + version + sizeCount) + size TOC (8 bytes per entry: pointSize
  // + pad3 + absolute sectionBase) + one full v4 payload per size whose style
  // TOC dataOffsets are absolute-in-bundle. Only the requested size section is
  // activated: intervals land in RAM exactly like load(), everything else
  // stays on disk and is read on demand via the same absolute offsets.
  // Returns true on success. pointSize must exist in the bundle TOC.
  bool loadBundle(const char* path, uint8_t pointSize);

  // Pre-read glyphs needed for the given UTF-8 text from SD card.
  // styleMask: bitmask of styles to prewarm (bit 0=regular, 1=bold, 2=italic, 3=bolditalic).
  // Default 0x0F = all present styles.
  // When metadataOnly=true, only glyph metrics are loaded (no bitmap data).
  // Returns number of glyphs that couldn't be loaded (0 on full success).
  int prewarm(const char* utf8Text, uint8_t styleMask = 0x0F, bool metadataOnly = false);

  // Build a compact advance-only table for layout measurement.
  // Extracts ALL unique codepoints from words (no MAX_PAGE_GLYPHS cap),
  // batch-reads advanceX from SD, stores in a sorted per-style table.
  // extraText: optional additional codepoints to warm in the same SD pass
  // (e.g. shaped Arabic presentation forms the measurement path will look up).
  // Returns number of codepoints not found in font coverage.
  int buildAdvanceTable(const char* utf8Text, uint8_t styleMask = 0x0F, const char* extraText = nullptr);
  int buildAdvanceTable(const std::vector<std::string>& words, bool includeHyphen, uint8_t styleMask = 0x0F,
                        const char* extraText = nullptr);

  // Look up advanceX for a codepoint from the advance table.
  // Returns the 12.4 fixed-point advance, or 0 if not found.
  uint16_t getAdvance(uint32_t codepoint, uint8_t style) const;

  // Returns true if advance table is populated for at least one style.
  bool hasAdvanceTable() const;

  // Free mini data for all styles and restore stub EpdFontData.
  // Preserves the persistent advance cache so repeated layout passes can reuse
  // previously fetched metrics.
  void clearCache();

  // 退出阅读器时调用：无条件释放所有 style 的渲染缓存（最后一页字形位图 + mini
  // kern 矩阵），并清空 advance 表，使 free/largest 回弹到接近打开前水平。
  // 与 clearCache() 的区别：clearCache 受 MINI_RETAIN_MIN_FREE_HEAP 地板保护、且保留
  // advance 表（供布局复用）；本方法不受地板限制，同时清空 advance 表。
  // 注意：fullIntervals（码点区间表）是字体查找必需，保持常驻，不在此释放；
  // kern/lig 类表属字体功能数据亦保留，避免 UI 重绘中文时反复重读 SD。
  void releaseRenderCache();

  // [2026-10-27 翻页保活·方案A] 阅读会话专用：页与页之间的"轻量 trim"，替代 PrewarmScope
  //   原 clearCache() 的每页清场。与 clearCache() 的两点区别：
  //   ① 不清 overflow 池 —— 32 槽按需字形跨页存活，回翻最近读过的页时大部分字形直接命中，
  //     不再逐字重读 SD（"返回去原来那页的字没了"的直接根因就是每页清 overflow）；
  //   ② mini 数据保留地板从 40KB 降到 24KB（MINI_RETAIN_MIN_FREE_HEAP_READING）——
  //     阅读稳态 free 在 15~50KB 摆动，40KB 地板下保留几乎从不生效（每页全清重建 =
  //     分配抖动碎片化 = SD 瞬态失败/熔断的温床）；24KB 地板下 free≥24KB 时 arena
  //     存活，ensureArrayCapacity 直接复用不再 free/alloc，堆低时仍自动释放不碍事。
  //   advance 表照常保留（布局复用，与 clearCache 同）。
  void trimForNextPage();

  // Drop the persistent advance cache. Call when unloading the SD font or
  // when font/size/family/glyph-table state changes.
  void clearPersistentCache();

  // 作用: 从 SD 按 contentHash 命名的缓存文件恢复 advance 表; 字体 load() 末尾调用。
  // 恢复后(通常已填满)后续改 orientation/边距触发的 rebuildIndex 复用本表, 不再从 .cpfont 整表重读 SD。
  bool loadAdvanceCache();
  // 作用: 把 advance 表增量落盘(按 contentHash 命名); 退出阅读器/填满/增长超阈值时调用。const 方法靠 mutable 成员记录节流状态。
  bool saveAdvanceCache() const;

  // Returns pointer to the managed EpdFont for a given style.
  // Returns nullptr if the style is not present.
  EpdFont* getEpdFont(uint8_t style = 0);

  // Returns true if the given style is present in this font file.
  bool hasStyle(uint8_t style) const;

  // Resolve requested style bits to the closest present style.
  uint8_t resolveStyle(uint8_t style) const;

  // Resolve every requested style bit through fallback and return the actual
  // styles that need cache/advance preparation.
  uint8_t resolveStyleMask(uint8_t styleMask) const;

  // Number of styles present in this font file.
  uint8_t styleCount() const { return styleCount_; }

  // Returns true if the glyph pointer points into the overflow buffer.
  bool isOverflowGlyph(const EpdGlyph* glyph) const;

  // Returns the bitmap for an on-demand-loaded (overflow) glyph.
  const uint8_t* getOverflowBitmap(const EpdGlyph* glyph) const;

  // Extract SdCardFont* from an opaque glyphMissCtx pointer.
  // Used by GfxRenderer::getGlyphBitmap() to recover the SdCardFont from EpdFontData::glyphMissCtx.
  static SdCardFont* fromMissCtx(void* ctx);

  // [2026-12-01 字形预取·按页生命周期] mini 位图区是否在位(releaseRenderCache/空闲卸载后为
  //   false)。供列表页检测"预取缓存被外部释放(阅读器退出/空闲卸载会清 mini, 而弹栈返回不重跑
  //   onEnter)"并重新 prewarm 当前页。
  bool hasRenderCache() const;

  // [2026-10-27 墓碑饿死修复] 公开收割入口: 物理释放已过 2s 宽限期的墓碑数组。
  //   供「不经过字形查找也要跑」的路径调用(render 跳帧/退出兜底)——原收割点全挂在
  //   字体查找/排版路径上, SD 故障导致整帧跳过时无人收割 → 僵尸墓碑把堆钉死在
  //   free=7.6KB → SD 持续失败 → 跳帧持续 → 死锁(2026-10-27《阮陈恩静》35099~43733 实证)。
  static void reapTombstonesNow();
  // [2026-11-03 Fix A] 强制收割入口: 绕过 2s 宽限期, 物理释放环 + 溢出 FIFO 内的【全部】墓碑堆块。
  //   仅限「退出阅读器 onExit」路径调用 —— 该路径经 ActivityManager::exitActivity() 持有 RenderLock
  //   (renderingMutex), 渲染任务(core1)须先取此锁才能 render(), 故 onExit 期间渲染任务被挡在锁外,
  //   绝无并发读这些字体数组的可能, 强制释放零 UAF 窗口。其余路径(跳帧兜底)仍用 reapTombstonesNow()。
  static void reapTombstonesForce();

  // [2026-10-13 方向A] 设置/清除"测量态"标记。
  // 布局测量(GfxRenderer::getTextAdvanceX)在调用本字体 getGlyph 兜底前, 置 true, 使 onGlyphMiss
  //   只加载 advanceX 度量、跳过位图 new[]+SD 读(位数组是堆大头; GBK/UTF-8 长行索引构建期
  //   decodeToUtf8 的 lineMap 等连续堆块紧张, 借此减压)。绘制路径(drawText)从不调用本方法,
  //   故绘制态恒为 false、始终拉位图。ESP32 阅读任务单线程, 同步置位/清除无竞态。const 以便
  //   getTextAdvanceX(const) 调用。
  void setMeasureMode(bool on) const { measureMode_ = on; }

  struct Stats {
    uint32_t prewarmTotalMs = 0;
    uint32_t sdReadTimeMs = 0;
    uint32_t seekCount = 0;
    uint32_t uniqueGlyphs = 0;
    uint32_t bitmapBytes = 0;
  };
  void logStats(const char* label = "SDCF");
  void resetStats();
  const Stats& getStats() const { return stats_; }

  // Content hash of the file header + style TOC entries (computed during load).
  // Used to generate deterministic font IDs for section cache invalidation.
  uint32_t contentHash() const { return contentHash_; }

 private:
  // Per-style metadata (parsed from file header/TOC)
  struct CpFontHeader {
    uint32_t intervalCount = 0;
    uint32_t glyphCount = 0;
    uint8_t advanceY = 0;
    int16_t ascender = 0;
    int16_t descender = 0;
    bool is2Bit = false;
    uint16_t kernLeftEntryCount = 0;
    uint16_t kernRightEntryCount = 0;
    uint8_t kernLeftClassCount = 0;
    uint8_t kernRightClassCount = 0;
    uint8_t ligaturePairCount = 0;
  };

  // All per-style data: file offsets, intervals, kern/lig, prewarm cache, EpdFont
  struct PerStyle {
    CpFontHeader header{};

    // File layout offsets for this style's data sections
    uint32_t intervalsFileOffset = 0;
    uint32_t glyphsFileOffset = 0;
    uint32_t kernLeftFileOffset = 0;
    uint32_t kernRightFileOffset = 0;
    uint32_t kernMatrixFileOffset = 0;
    uint32_t ligatureFileOffset = 0;
    uint32_t bitmapFileOffset = 0;

    // Full intervals loaded from file (kept in RAM for codepoint lookup)
    EpdUnicodeInterval* fullIntervals = nullptr;
    EPD_PACKED_BEGIN
    struct BmpInterval16 {
      uint16_t first;
      uint16_t last;
      uint16_t offset;
    } EPD_PACKED_ATTR;
    EPD_PACKED_END
    static_assert(sizeof(BmpInterval16) == 6, "BmpInterval16 must remain compact");
    BmpInterval16* bmpIntervals = nullptr;
    bool intervalsAreBmp16 = false;

    // Persistent kern-class + ligature tables (lazy-loaded on first prewarm).
    // The full kern MATRIX is NOT resident — on Literata-class fonts a single
    // style's matrix is ~36-42KB contiguous, and 4 styles' worth won't fit
    // alongside bitmaps + framebuffer on a 380KB device. Only kernLeftClasses
    // and kernRightClasses (small codepoint→classId tables, ~3KB each) stay
    // resident; the matrix is reconstructed per-page as miniKernMatrix.
    EpdKernClassEntry* kernLeftClasses = nullptr;
    EpdKernClassEntry* kernRightClasses = nullptr;
    EpdLigaturePair* ligaturePairs = nullptr;
    bool kernLigLoaded = false;

    // Stub EpdFontData returned when not prewarmed
    EpdFontData stubData{};

    // Mini EpdFontData built during prewarm. Buffers are kept-if-fits across pages
    // (capacities below track allocated sizes): freeing and reallocating slightly
    // different sizes on every page turn was a primary heap fragmenter — each page's
    // freed hole rarely fit the next page's need, so maxAlloc eroded all session.
    // The per-render PrewarmScope calls clearCache() -> resetStyleMiniData(), which
    // keeps both the allocations AND the loaded data. Buffers: reuse means
    // ensureArrayCapacity early-returns once capacities converge on the book's
    // max, so page turns stop touching the allocator (the free/realloc-per-page
    // pattern was a primary heap fragmenter). Data: the next prewarm
    // subset-checks against the resident tables (see prewarmStyle), so the idle
    // prewarm of page N+1 serves the actual turn with zero SD reads. Retention
    // is bounded two ways in resetStyleMiniData(): a heap floor frees outright
    // under pressure, and sustained underuse (an outlier page's oversized bitmap
    // arena) frees after a few consecutive low-use rebuilds. freeStyleMiniData()
    // remains the full teardown (zeroes capacities) for style eviction / font
    // unload.
    EpdFontData miniData{};
    EpdUnicodeInterval* miniIntervals = nullptr;
    EpdGlyph* miniGlyphs = nullptr;
    uint8_t* miniBitmap = nullptr;
    uint32_t miniIntervalCount = 0;
    uint32_t miniGlyphCount = 0;
    uint32_t miniIntervalCapacity = 0;
    uint32_t miniGlyphCapacity = 0;
    uint32_t miniBitmapCapacity = 0;
    // Bitmap bytes the current page actually used (set by prewarmStyle), the
    // underuse-hysteresis signal; 0 = no bitmap built this scope (metadata-only
    // prewarm), which leaves the hysteresis counter untouched.
    uint32_t miniBitmapUsed = 0;
    uint8_t miniUnderuseRuns = 0;
    // True when the resident mini was built metadata-only (no bitmaps): it can
    // serve metadata requests but a full render request must rebuild.
    bool miniMetadataOnly = false;
    // Set by a rebuild, consumed by resetStyleMiniData: gates the underuse
    // hysteresis to one evaluation per rebuild (scopes reset twice, and subset
    // hits load nothing new to judge).
    bool miniHysteresisPending = false;

    // Per-page mini kern matrix (built by buildMiniKernMatrix on each full
    // prewarm). miniKernLeftClasses/miniKernRightClasses map ONLY the codepoints
    // used on the current page to renumbered class IDs (1..miniKern*ClassCount).
    // miniKernMatrix is a small miniKernLeftClassCount × miniKernRightClassCount
    // flat matrix. Typical Latin page: ~25×25 matrix = ~625 bytes per style vs
    // ~36KB for the full Literata matrix — ~50× reduction.
    EpdKernClassEntry* miniKernLeftClasses = nullptr;
    EpdKernClassEntry* miniKernRightClasses = nullptr;
    uint16_t miniKernLeftEntryCount = 0;
    uint16_t miniKernRightEntryCount = 0;
    uint8_t miniKernLeftClassCount = 0;
    uint8_t miniKernRightClassCount = 0;
    int8_t* miniKernMatrix = nullptr;
    // Kept-if-fits capacities, same rationale as the mini glyph buffers above.
    uint16_t miniKernLeftCapacity = 0;
    uint16_t miniKernRightCapacity = 0;
    uint32_t miniKernMatrixCapacity = 0;

    // The EpdFont whose data pointer we manage
    EpdFont epdFont{&stubData};

    bool present = false;
  };

  PerStyle styles_[MAX_STYLES] = {};
  uint8_t styleCount_ = 0;

  char filePath_[128] = {};

  // Overflow context: glyphMissHandler needs to know which style it's serving
  struct OverflowContext {
    SdCardFont* self;
    uint8_t styleIdx;
  };
  OverflowContext overflowCtx_[MAX_STYLES] = {};

  // Shared on-demand overflow buffer (ring buffer of glyphs loaded via glyphMissHandler)
  // [2026-10-21 列表卡顿修复] 8 → 64: 原容量 8 装不下 UI 列表一屏的 CJK 工作集(最近阅读 8 行标题
  //   ≈50+ 个不同汉字, 且截断测量+正式绘制多趟访问), 环形逐出导致每次渲染 100% 未命中 → 每个字形
  //   都重新 open .cpfont + seek + read(~6-12ms/字) → 真机实测 trunc=639ms + text=251ms/帧。
  //   64 槽可容纳整屏工作集, 首帧装载后命中, SD 读归零。内存代价(堆上, SdCardFont 为 new 分配,
  //   不动 .bss/DRAM total): 槽位表 64×~32B≈2KB + 位图按需 new(64×~150B≈10KB 上限), 78KB 空闲堆可承受。
  //   阅读器路径不受影响(PrewarmScope 走 miniData 大 arena, overflow 只兜 UI 屏幕的散字)。
  // [2026-10-27 换内存 64->32] 用户要求"弃速度换内存": 槽位表 ~1KB + 位图上限 ~5KB(省 ~7KB 堆)。
  //   代价: 一屏 ~50 个 CJK 散字装不满 32 槽 → 部分字回落按需装载(有常驻句柄后 ~1-3ms/字,
  //   远好于当年 8 槽时代的 6-12ms 冷开), UI 菜单每帧多几十 ms; 一行常量可回调。
  // [2026-11-22 三档实测定档回滚 48→32] 48/64 槽版堆被吃穿(largest 稳态 10.9KB, OOM 守卫/PNG
  //   连锁失败)。与 mini 预算 16KB 一起回滚到 2026-10-27 长期验证的稳态组合: 16KB+32 槽 ≈ 23KB
  //   缓存footprint(largest 回 ~30KB)。10 行页 distinct ~105 ≈ mini 72 + overflow 32 = 104 覆盖。
  static constexpr uint32_t OVERFLOW_CAPACITY = 32;
  struct OverflowEntry {
    EpdGlyph glyph;
    uint8_t* bitmap = nullptr;
    // [2026-10-27 槽内缓冲复用] bitmap 缓冲的实际容量: 淘汰时缓冲不释放, 新字形装进来时
    //   容量够就直接原地复用(零 new/free → 掐断"每页 60~90 次位图 new/free 全进墓碑排 2s"
    //   的垃圾源 —— v6 log 实证这是 largest 钉 7156/SD 失败风暴的直接推手); 仅更大字形
    //   需要时才扩容(旧缓冲走墓碑)。
    uint32_t bitmapCap = 0;
    uint32_t codepoint = 0;
    uint8_t styleIdx = 0;
  };
  OverflowEntry overflow_[OVERFLOW_CAPACITY] = {};
  uint32_t overflowCount_ = 0;
  uint32_t overflowNext_ = 0;

  // [2026-10-21 冷装载提速] overflow 按需装载的常驻只读句柄。原实现每个字形 miss 都完整走
  //   openFileForRead(FAT 路径解析)+seek+read+close(实测 ~10-30ms/字, 见 .cpp onGlyphMiss 注释),
  //   进新目录/翻新页的冷装载变成几十次重复开文件。改为句柄常驻(与阅读器整个会话持书文件同一
  //   先例), 单字装载降到 seek+read(~1-3ms)。关闭时机: closeOverflowFile(), 由 clearOverflow()
  //   (clearCache/releaseRenderCache/freeAll 全覆盖, 含析构)与装载失败兜底调用; SD 拔卡后读
  //   失败自动关, 下次 miss 重新 open 自愈。SdCardFont 为 new 分配, 成员在堆上, 不动 .bss。
  HalFile overflowFile_{};         // 常驻只读句柄(一次 openFileForRead, 多次 seek+read)
  bool overflowFileOpen_ = false;  // overflowFile_ 是否处于打开状态
  void closeOverflowFile();        // 关闭常驻句柄(幂等)

  // [2026-10-27 SD 失败熔断] 字形 SD open/seek/read 连续失败计数与冷却闸(实例成员, 堆上, 不动 .bss):
  //   连续失败满 16 次 → 冷却 5s, 期间 onGlyphMiss/prewarmStyle 直接放弃不碰 SD —— 打断
  //   "SD 故障 → 每字 2 次 SD 往返(真字+U+FFFD) + 每条 ERR log"的风暴(2026-10-27 实测
  //   单帧 GFX 1182ms)。冷却到点自动重试; SD 恢复则首个成功清零计数。跨任务读写为良性
  //   竞态(最坏多一次重试), 无需加锁。
  uint32_t sdFailStreak_ = 0;       // 连续 SD 失败计数(成功清零)
  uint32_t sdCooldownUntilMs_ = 0;  // 冷却截止 millis(); 0=未在冷却
  // [2026-10-27 丢字可观测] 丢字日志节流时间戳(实例字段, 堆上, 零 .bss 成本):
  //   冷却早退(L2150)与低堆闸门(L2161)都是"每字形一触"的热点, 若每次都打 log 会刷屏
  //   (冷却期整帧/整页每字形都走这两个早退)。用此字段把"丢字事件"节流到每实例约 1s 一条,
  //   既能让用户肉眼看到"此刻正在丢字(tofu)", 又不淹没其它日志。
  uint32_t lastDropLogMs_ = 0;      // 上次打印丢字日志的 millis(); 节流用
  // [2026-11-27 低堆自愈] 上次"低堆压力释放"的 millis()(2s 节流, 防每次 miss 都走释放路径)。
  //   背景: 2026-11-27 真机把 largest 压到 3.9KB(< 字形闸门 4KB)后, 整屏豆腐且【无法自愈】——
  //   低水位回弹(trimForNextPage 里的 kReadingPressureReleaseLargest)只挂在【阅读页渲染结束】
  //   (FontCacheManager keep 模式析构)上, 进菜单后阅读页不再渲染 → 回弹停摆 → 豆腐锁死。
  //   本字段支撑"字形闸门内就地自愈": 低堆时先释放本实例位图 arena 换回连续大块, 再继续装载。
  uint32_t lastPressureReleaseMs_ = 0;
  // 【作用】判断是否处于 SD 失败冷却期(期间跳过所有字体 SD 访问)。实现见 .cpp。
  // 【返回值】bool — true=冷却中, 调用方应直接放弃本次 SD 访问。
  bool sdCooldownActive() const;
  // 【作用】记录一次字体 SD 访问失败: 满 16 的倍数进 5s 冷却, 打一条带堆快照(free/largest)的
  //         一次性日志 —— SD 层全线失败八成是堆被打穿, log 里必须能直接看到快照。
  // 【入参】where — 失败环节名(仅日志)。
  void sdNoteFailure(const char* where);
  // 【作用】记录一次字体 SD 访问成功: 清零失败计数(证明 SD 恢复, 冷却自然失效)。
  void sdNoteSuccess() { sdFailStreak_ = 0; }


  // Compact advance-only table for layout measurement (per-style).
  // Built by buildAdvanceTable(), queried by getAdvance().
  struct AdvanceEntry {
    uint32_t codepoint;
    uint16_t advanceX;  // 12.4 fixed-point
  };
  // Per-style advance table. Sorted by codepoint for binary lookup.
  // Bounded to ADVANCE_CACHE_LIMIT entries; persists across layout passes
  // (across calls to clearCache()) so repeated indexing of the same font
  // amortizes SD reads. Cleared only on font unload or clearPersistentCache().
  // [2026-11-27 ★内存回归回滚★] 1536 → 768(原值)。
  //   背景: 上一版为了《三国演义》远跳建索引提速把本常量从 768 提到 1536, 单实例代价 =
  //     advance 固定表 768×8B=6KB → 1536×8B=12KB(+6KB) + 共享 merge scratch 同步 +6KB
  //     = 每实例 +12KB 【连续块】; 阅读态同时驻留两个实例(正文尺寸实例 + 14pt UI 回退实例,
  //     后者未走 light 路径) → 合计 +24KB, 再叠加本轮新增的 wideCache(4KB×2) = +32KB。
  //   真机后果(2026-11-27): 300KB 无 PSRAM 堆的最大连续块 largest 从健康态 30.9KB 被压到
  //     3.9KB < 字形装载闸门 4KB → 全局豆腐块("glyph DROP(low-heap)"), 菜单中文全变方块。
  //   为什么 768 够用: 本轮新增的 wideCache(测宽二级缓存)正是为"表外长尾字"设计的 ——
  //     表满后表外字走 onGlyphMiss → wideCache 命中即免 SD 读, 不再需要靠扩大表容量来
  //     兜长尾。即"表容量回 768 + wideCache 兜长尾"= 提速目的保留, 内存回到已验证基线。
  //   代价: 首次遇到某个长尾字仍要一次 SD 读(之后命中 wideCache), 建索引首遍略慢于 1536 版。
  static constexpr uint32_t ADVANCE_CACHE_LIMIT = 768;
  // [2026-10-27 advance table 固定容量·一次性分配] 每 style 一张固定容量表(=ADVANCE_CACHE_LIMIT),
  //   首次使用时 new 一次,
  //   之后所有合并都复用同一块(memcpy 回表), 彻底消除原 per-call `new AdvanceEntry[mergedCap]`
  //   (~6KB/次, mergedCap 逐次增长 655→735→741) + deferredFree 墓碑搅动造成的堆碎片 —— historical
  //   《阮陈恩静》spine6 "mergeIntoAdvanceTable: alloc failed" 反复静默重启的根因。
  //   ⚠ 本表必须用【指针 + 惰性一次性分配】, 绝不能做成类内固定数组成员: 成员数组会让 sizeof(SdCardFont)
  //   暴增, 使第 2 个字体(UI 14pt 中文回退)的 new SdCardFont() 找不到连续大块而失败 → 首页中文
  //   全变成 ◆(2026-10-27 实测回归)。指针方案结构体大小不变, 缓冲仍堆分配(零 .bss/DRAM 影响);
  //   未分配时指针为 null、size==0, 表视为空(getAdvance 返回 0, 布局走慢路径自愈)。
  AdvanceEntry* advanceTable_[MAX_STYLES] = {};  // ADVANCE_CACHE_LIMIT 容量固定表(惰性一次性分配, 复用)
  uint32_t advanceTableSize_[MAX_STYLES] = {};
  AdvanceEntry* advanceMergeScratch_ = nullptr;  // 共享合并 scratch(惰性一次性分配, 同容量; 合并串行)
  // [UI-only 轻量缓存·2026-11-24] 本实例的 advance 缓存容量上限。
  //   默认 = ADVANCE_CACHE_LIMIT(768), 阅读器行为完全不变; 仅 UI-only 页面经
  //   setLightAdvanceCache() 降到 192(loadFamilyUiOnly 路径)。
  //   【必须用实例字段而不是改 constexpr】constexpr 是全体 SdCardFont 共享的编译期常量,
  //   阅读器正文排版需要满额容量, 只有 UI-only 页面的实例要小容量。
  uint32_t advanceCacheLimit_ = ADVANCE_CACHE_LIMIT;
  // 落盘节流: advanceDirty_ 记录上次保存后表是否变化; advanceSavedTotal_ 记录上次落盘的总条目数, 用于"增长超阈值才写回"
  mutable bool advanceDirty_ = false;
  mutable uint32_t advanceSavedTotal_ = 0;
  bool advanceTableLookup(uint8_t styleIdx, uint32_t codepoint, uint16_t* outAdvance) const;
  // Merge sortedNew (sorted by codepoint, no overlap with existing) into the
  // advance table for styleIdx, preserving sort order; cap-truncates the tail.
  void mergeIntoAdvanceTable(uint8_t styleIdx, const AdvanceEntry* sortedNew, uint32_t newCount);

  // [2026-11-27 测宽二级缓存·表外字/缺字] advance 表(768 条)装不下的长尾字, 排版测量时逐字
  //   落 onGlyphMiss 做真实 SD 查询(seek+read 元数据 ~1-3ms/字) —— 《三国演义》建索引实测每页
  //   ~30 个表外/缺字 ≈ 66ms/页(13~15 页/秒的元凶); 且字体覆盖缺口(如 U+FE54)是固定集合,
  //   每页重复白查(真机 log: 缺字 DROP 每 2s 一条贯穿整个建索期)。本缓存把"表外字宽度 +
  //   缺字标记"存进 RAM(256 条直接映射 × 8B = 2KB, 惰性一次性分配), 命中免 SD 读 ——
  //   建索引/锚定翻页/正常阅读长尾字多的书全部受益。
  //   ★容量 512→256: 512×8B=4KB/实例 × 2 实例 = 8KB, 在 300KB 堆里是奢侈(2026-11-27 内存
  //     回归教训: 大块常驻连续内存是压垮 largest 的元凶)。256 条 × 2KB 足够覆盖"热点长尾字",
  //     冷门字多查一次 SD 不致命。
  //   ★分配前必须过堆闸(见 wideCachePut): largest 不够就不建缓存, 走慢路径自愈 ——
  //     本缓存是"提速项", 绝不能因为它把堆打穿(宁可慢, 不可崩/不可豆腐)。
  //   生命周期与 advance 表同层(clearPersistentCache 释放): 只随字体实例存在, 数值与字体
  //   文件绑定不变, 无失效问题。light(UI-only)实例不分配(守住轻量实例 ~6KB 预算)。
  //   并发: 测量路径跑在 loopTask(索引构建, 持 indexMutex_)与 render 任务, 跨任务读写走
  //   tag/payload 原子序(writer: payload 先、tag release 收尾; reader: tag acquire 后才读
  //   payload) —— 最坏情形是"读到旧值=当 miss 走慢路径", 结果仍正确, 与 overflow 环同款容忍。
  struct WideEntry {
    std::atomic<uint32_t> tag;      // codepoint+1(0=空槽); release 收尾写入 = 有效标记
    std::atomic<uint32_t> payload;  // advanceX(低16b) | styleIdx(8b) | missing(8b, 1=字库缺字)
  };
  static constexpr uint32_t WIDE_CACHE_CAPACITY = 256;  // 2KB; 直接映射(碰撞即覆盖, 稀疏长尾局部性好)
  mutable WideEntry* wideCache_ = nullptr;              // 惰性一次性分配(首次回填时), 全 0 = 空
  // [测宽命中合成字形] 缓存命中时仍须返回 EpdGlyph*(调用方即取 advanceX 即弃): 8 个轮换槽
  //   免去每次 SD/堆开销; 仅 advanceX 有效(dataLength=0), 绘制态绝不走本缓存(见 onGlyphMiss 守卫)。
  mutable EpdGlyph synthGlyphs_[8] = {};
  mutable uint32_t synthNext_ = 0;
  // 【返回值】0=未命中; 1=命中且有字(outAdv 有效); 2=命中且字库缺字(调用方恒 tofu)。
  int wideCacheGet(uint32_t cp, uint8_t styleIdx, uint16_t& outAdv) const;
  void wideCachePut(uint32_t cp, uint8_t styleIdx, uint16_t adv, bool found) const;

  Stats stats_;
  uint32_t contentHash_ = 0;
  bool loaded_ = false;

  // [2026-10-13 方向A] 测量态标记(见 setMeasureMode)。mutable 以便 const 方法调用。
  // onGlyphMiss 据此跳过位图分配/读取、仅取 advanceX; 绘制态恒为 false、始终拉位图。
  mutable bool measureMode_ = false;

  // Per-style helpers
  void freeStyleMiniData(PerStyle& s);
  // [2026-11-27 低堆自愈] releasePressureForLargest —— 在字形装载闸门(largest<4KB)内就地
  //   释放本实例的位图 arena(miniBitmap/miniGlyphs/miniIntervals), 换回一块大连续空间,
  //   让"largest 卡在 3.9KB → 全屏豆腐且无法自愈"变成"释放 → ~2s 后墓碑收割回堆 → 恢复出字"。
  //   为什么不能只靠 trimForNextPage: 它的低水位回弹只挂在【阅读页渲染结束】(进菜单后不触发),
  //   而豆腐恰恰最容易在菜单里出现(菜单 CJK 字形多、arena 重建频繁)。
  //   安全性: 走 freeStyleMiniData 的墓碑延迟释放(2s 宽限), 并发读不会被 UAF;
  //   代价: 被释放的 style 在下一次 prewarm 之前会画空白(下一帧 prewarm 即重建)。
  //   【入参】styleIdx —— 需要释放的 style(只释放这一个,  blast radius 最小)。
  //   【返回值】无。
  void releasePressureForLargest(uint8_t styleIdx);
  // [2026-10-27 方案A] mini 数据保留地板(原 .cpp 内常量, 移入类内供默认参数引用):
  //   40KB = 通用地板(clearCache 路径, EPUB section 构建共存场景); 阅读会话地板
  //   (MINI_RETAIN_MIN_FREE_HEAP_READING, trimForNextPage 路径)。
  //   [2026-10-27 v6 24KB→8KB] 24KB 地板被真机证伪(《阮陈恩静》log): 阅读稳态 free 仅
  //   8~30KB, 常年 < 24KB → 每页翻页都触发 freeStyleMiniData 整块拆除 → 16KB 块反复
  //   free/alloc + 墓碑搅动 → 堆 largest 钉在 7156B → SD 失败风暴。保活机制在最需要它
  //   的时刻选择了拆——本末倒置。
  //   [2026-10-27 v13 8KB→4KB] 8KB 地板仍被谷底击穿(《阮陈恩静》v11 log): 刷新+prefetch
  //   叠加窗 free 跌到 3.1~11K(minFree=3.1K), 地板拆掉 mini → 每页 ~23K 僵尸(页首收割
  //   +9964/+11160/+19360 实证), keep 模式在快读时被架空。4KB = 只在 4K 以下真 OOM 边缘
  //   才放行拆除; 边距 v12 加大后谷底抬高 ~2K, 4K 地板触发频率应大幅下降。风险: 谷底
  //   <4K 时 mini 仍驻留, 大分配靠各自堆闸失败重试(advance merge 已实证优雅失败)。
  static constexpr size_t MINI_RETAIN_MIN_FREE_HEAP = 40u * 1024u;
  static constexpr size_t MINI_RETAIN_MIN_FREE_HEAP_READING = 4u * 1024u;
  // Per-scope variant: drop the page's data, keep the allocations (see the
  // PerStyle comment). May escalate to freeStyleMiniData under heap pressure
  // or sustained underuse.
  // [2026-10-27 方案A] minFreeHeapFloor —— 保留地板可调: 默认 MINI_RETAIN_MIN_FREE_HEAP(40KB,
  //   原 clearCache 行为不变); trimForNextPage 传 8KB 阅读地板(v6), 阅读全程保住 arena
  //   (翻页零 free/alloc, 预算改按常驻容量取 —— 见 prewarmStyle), 真·低堆(<8KB)才自动释放。
  void resetStyleMiniData(PerStyle& s,
                          size_t minFreeHeapFloor = MINI_RETAIN_MIN_FREE_HEAP);
  void freeStyleAll(PerStyle& s);
  void freeStyleKernLigatureData(PerStyle& s);
  void freeStyleMiniKern(PerStyle& s);
  bool loadStyleKernLigatureData(PerStyle& s);
  bool buildMiniKernMatrix(PerStyle& s, const uint32_t* codepoints, uint32_t cpCount);
  void applyKernLigaturePointers(PerStyle& s, EpdFontData& data) const;
  void applyGlyphMissCallback(uint8_t styleIdx);
  int32_t findGlobalGlyphIndex(const PerStyle& s, uint32_t codepoint) const;
  int fetchAdvancesForCodepoints(uint32_t* codepoints, uint32_t cpCount, uint8_t styleMask);
  template <typename Iter>
  int buildAdvanceTableRange(Iter begin, Iter end, bool includeSpace, bool includeHyphen, uint8_t styleMask,
                             const char* extraText = nullptr);
  int prewarmStyle(uint8_t styleIdx, const uint32_t* codepoints, uint32_t cpCount, bool metadataOnly);

  // Global helpers
  void freeAll();
  void clearOverflow();
  static void computeStyleFileOffsets(PerStyle& s, uint32_t baseOffset);

  // Shared v4 core of load()/loadBundle(): reads the 32-byte v4 header + style
  // TOC + intervals from the file's CURRENT position. load() opens at offset 0;
  // loadBundle() seeks to the size section base first. All dataOffset values in
  // the style TOC are absolute in the open file, so both formats share this.
  bool loadFrom(HalFile& file);

  // Static callback for EpdFontData::glyphMissHandler (per-style via OverflowContext)
  static const EpdGlyph* onGlyphMiss(void* ctx, uint32_t codepoint);

  // Static callback for EpdFontData::coverageHandler: answers hasCodepoint()
  // from the RAM-resident full interval table, without SD I/O.
  static bool onCoverageQuery(void* ctx, uint32_t codepoint);
};

// [2026-12-01 取证补桩] 绘制态字形 miss 计数(跨所有 SdCardFont 实例累计, 非线程安全 ——
//   只在渲染路径计数, 渲染任务单线程串行)。用途: 验证"列表页截断缓存命中后 text 桶
//   250~318ms = drawText 对 overflow ring(8 槽)未命中的字形逐字 SD 读(~1-3ms/字)"。
//   计数点在 onGlyphMiss 的 ring 检查之后 —— 走到即必然发起一次 SD 往返(元数据+位图)。
void sdFontDebugResetDrawGlyphMiss();
uint32_t sdFontDebugGetDrawGlyphMiss();
