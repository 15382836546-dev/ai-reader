#pragma once

#include <cstdint>
#include <string>
#include <vector>

class GfxRenderer;
class SdCardFont;
struct SdCardFontFamilyInfo;
struct SdCardFontFileInfo;

class SdCardFontManager {
 public:
  SdCardFontManager() = default;
  ~SdCardFontManager();
  SdCardFontManager(const SdCardFontManager&) = delete;
  SdCardFontManager& operator=(const SdCardFontManager&) = delete;

  // Load the family's .cpfont at `pointSize`, or the nearest size it ships if
  // that exact size is not installed. Only one .cpfont file is loaded; other
  // sizes remain on disk. This keeps resident interval + kern/ligature tables to
  // one size's worth of memory. Returns true on success.
  bool loadFamily(const SdCardFontFamilyInfo& family, GfxRenderer& renderer, uint8_t pointSize);

  // Additively load the .cpfont of `family` at the exact physical `pointSize`
  // (used for size-matched CJK UI fallback alongside the reader-size font).
  // Does not unload anything. If a font of that size is already loaded its id
  // is reused. Returns the font id, or 0 if the family has no file at that size
  // or loading failed.
  int loadFamilyExtraSize(const SdCardFontFamilyInfo& family, GfxRenderer& renderer, uint8_t pointSize);

  // [UI-only 精简加载·2026-11-24] 只装家族在【精确】`pointSize` 上的那一个 .cpfont 实例。
  //   与 loadFamily 的关键区别: loadFamily 装的是【reader 尺寸】实例, 随后 setupUiFallbacks
  //   还会再装 14pt / 16pt 两个 UI 尺寸 —— 对"只画 UI 文案、不显示正文"的页面(传书/扫码/
  //   设置)而言是纯白载: 每个实例含 advance 表 6144B + 区间表 504B + kern 类表 ≈2.3KB,
  //   三个实例合计 ≈26KB(真机实测 onEnter free 156084B→129772B 的差额)。
  //   本方法只装一个实例 → 堆开销 ≈8KB。
  //   尺寸必须【精确】匹配(用 findFile 而非 findNearestSize): UI 档位与 SD 实例的 advance
  //   口径必须一致, 混排会逐字错位(见 GfxRenderer::resolveTextFontId 注释)。
  //   加载后 manager 状态与 loadFamily 一致(currentFamilyName/getFontId/unloadForIdle 均正常),
  //   便于 unloadForIdle 正常回收, 也避免两族并存吃双份。
  bool loadFamilyUiOnly(const SdCardFontFamilyInfo& family, GfxRenderer& renderer, uint8_t pointSize);

  // Unload everything, unregister from renderer.
  void unloadAll(GfxRenderer& renderer);

  // Look up the font ID for the loaded family. Returns 0 if nothing loaded
  // or familyName doesn't match.
  int getFontId(const std::string& familyName) const;

  // [2026-11-30 状态栏标题 14pt 固定] 按【字号】查找已驻留实例的 fontId(纯查表, 绝不新装)。
  //   返回第一个 size 匹配的实例 ID; 没有该字号的驻留实例时返回 0。
  //   用途: 状态栏章节标题固定 14pt 时, 复用阅读会话内 setupUiFallbacks 必然已装的
  //   14pt UI 回退实例(reader 字号恰为 14 时去重直接复用正文全量实例) → 零新增内存。
  //   家族口径天然正确: manager 同一时刻只驻留一个家族(本书覆盖优先), 标题跟当前
  //   阅读会话的家族走。
  int getLoadedFontIdAtSize(uint8_t pointSize) const;

  // Get name of currently loaded family (empty if none).
  const std::string& currentFamilyName() const { return loadedFamilyName_; };

  // Point size that was actually loaded.
  // 0 if nothing loaded.
  uint8_t currentPointSize() const { return loadedPointSize_; };

  // [2026-11-27 TXT 卡顿修复] 当前驻留实例是否为 UI-only 轻量实例(loadFamilyUiOnly 装的
  //   单实例: advance 缓存 192 条 + 跳过 SD 恢复)。ensureLoaded 的"同族同字号早退"必须
  //   用它把关 —— 阅读器排版靠 768 条 advance 表 + SD 恢复才快, 复用轻量实例会让整场
  //   阅读退化成"advance miss → getGlyph 每字一次 SD 读"(~2s/页, 2026-11-27 真机实测)。
  bool currentIsLight() const { return loadedIsLight_; };

  // [UI-only 收敛·2026-11-24] 当前已加载的 .cpfont 实例个数。
  //   begin() 路径 = reader 尺寸 + 14pt + 16pt 三个(≈26KB); UI-only 路径 = 1 个(≈8KB)。
  //   传书页等"只画 UI 文案"的页面用它判断是否需要先 unload 再收敛到单实例。
  size_t loadedCount() const { return loaded_.size(); }

 private:
  struct LoadedFont {
    SdCardFont* font;  // heap-allocated, owned
    int fontId;
    uint8_t size;
  };
  static int computeFontId(uint32_t contentHash, const char* familyName, uint8_t pointSize);

  // Load+register a single .cpfont file and append it to loaded_.
  // Returns the font id, or 0 on failure (allocation, read, or id collision).
  // [UI-only 轻量缓存] lightAdvanceCache=true 时(仅 loadFamilyUiOnly 传)把该实例的
  //   advance 缓存容量降到 192 条 + 跳过 SD 恢复(阅读器路径默认 false, 行为不变)。
  int loadFile(const SdCardFontFileInfo& file, const char* familyName, GfxRenderer& renderer,
               bool lightAdvanceCache = false);

  std::string loadedFamilyName_;
  uint8_t loadedPointSize_ = 0;
  bool loadedIsLight_ = false;  // 驻留实例是否 UI-only 轻量(loadFamilyUiOnly 置 true, loadFamily/unloadAll 置 false)
  std::vector<LoadedFont> loaded_;
};
