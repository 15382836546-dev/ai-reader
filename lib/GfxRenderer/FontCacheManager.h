#pragma once

#include <EpdFontFamily.h>

#include <cstdint>
#include <map>
#include <string>

class FontDecompressor;
class SdCardFont;

class FontCacheManager {
 public:
  FontCacheManager(const std::map<int, EpdFontFamily>& fontMap, const std::map<int, SdCardFont*>& sdCardFonts);

  void setFontDecompressor(FontDecompressor* d);

  void clearCache();
  // [2026-10-27 方案A] 阅读会话页间保活 trim: 对 SD 字体走 trimForNextPage()(保 overflow 池 +
  //   mini 数据 24KB 阅读地板), 不清 overflow、不做每页清场。供 PrewarmScope keep 模式析构调用。
  void trimForNextPage();
  void prewarmCache(int fontId, const char* utf8Text, uint8_t styleMask = 0x0F);
  void logStats(const char* label = "render");
  void resetStats();

  // Scan-mode API: called by GfxRenderer::drawText() during scan pass
  bool isScanning() const;
  void recordText(const char* text, int fontId, EpdFontFamily::Style style);

  // The FontDecompressor pointer, needed by GfxRenderer::getGlyphBitmap()
  FontDecompressor* getDecompressor() const { return fontDecompressor_; }

  // RAII scope for two-pass prewarm pattern
  class PrewarmScope {
   public:
    // [2026-10-27 方案A] keepForNextPage —— 阅读会话保活模式:
    //   false(默认, 字典/字体预览等场景): 行为不变 —— 构造 clearCache() 清场, 析构 clearCache() 全释放;
    //   true(TXT 阅读页): 构造【不清缓存】, 析构走 trimForNextPage() —— overflow 32 槽跨页存活 +
    //     mini arena 24KB 地板保活, 回翻最近页大部分字形直接命中, 翻页不再 free/alloc 抖动。
    explicit PrewarmScope(FontCacheManager& manager, bool keepForNextPage = false);
    ~PrewarmScope();
    void endScanAndPrewarm();
    PrewarmScope(PrewarmScope&& other) noexcept;
    PrewarmScope& operator=(PrewarmScope&&) = delete;
    PrewarmScope(const PrewarmScope&) = delete;
    PrewarmScope& operator=(const PrewarmScope&) = delete;

   private:
    FontCacheManager* manager_;
    bool keepForNextPage_ = false;
    bool active_ = true;
  };
  PrewarmScope createPrewarmScope(bool keepForNextPage = false);

 private:
  const std::map<int, EpdFontFamily>& fontMap_;
  const std::map<int, SdCardFont*>& sdCardFonts_;
  FontDecompressor* fontDecompressor_ = nullptr;

  enum class ScanMode : uint8_t { None, Scanning };
  ScanMode scanMode_ = ScanMode::None;
  std::string scanText_;
  uint32_t scanStyleCounts_[4] = {};
  int scanFontId_ = -1;
};
