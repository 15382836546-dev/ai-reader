#include "SdCardFontManager.h"

#include <EpdFontFamily.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <SdCardFont.h>
#include <SdCardFontRegistry.h>

SdCardFontManager::~SdCardFontManager() {
  for (auto& lf : loaded_) {
    delete lf.font;
  }
}

// FNV-1a continuation: seeds with contentHash, then hashes family name + point size.
// Produces a deterministic ID that is stable across load/unload cycles and reboots,
// and changes when font content changes (different header/TOC = different contentHash).
int SdCardFontManager::computeFontId(uint32_t contentHash, const char* familyName, uint8_t pointSize) {
  static constexpr uint32_t FNV_PRIME = 16777619u;
  uint32_t hash = contentHash;
  while (*familyName) {
    hash ^= static_cast<uint8_t>(*familyName++);
    hash *= FNV_PRIME;
  }
  hash ^= pointSize;
  hash *= FNV_PRIME;
  int id = static_cast<int>(hash);
  return id != 0 ? id : 1;  // 0 is reserved as "not found" sentinel
}

// [UI-only 轻量缓存] UI-only 页面的 advance 容量: 传书/扫码/设置页只画 ~95 个 ASCII +
//   几十个 UI 文案用字, 192 条足够; 两块缓存(固定表+merge scratch)从 12,288B → 3,072B。
static constexpr uint32_t kUiOnlyAdvanceCacheLimit = 192;

int SdCardFontManager::loadFile(const SdCardFontFileInfo& file, const char* familyName, GfxRenderer& renderer,
                                 bool lightAdvanceCache) {
  auto* font = new (std::nothrow) SdCardFont();
  if (!font) {
    LOG_ERR("SDMGR", "Failed to allocate SdCardFont for %s", file.path.c_str());
    return 0;
  }
  // [UI-only 轻量缓存] 必须在 load() 之前设置: load() 依据它跳过 advance 缓存的 SD 恢复,
  //   merge/提取路径也按该容量截断。阅读器路径(lightAdvanceCache=false)完全不受影响。
  if (lightAdvanceCache) {
    font->setLightAdvanceCache(kUiOnlyAdvanceCacheLimit);
  }

  // Bundle files (.font, multi-size container) activate the one size section
  // this entry refers to; loose .cpfont files load as before. RAM residency is
  // identical either way: only the activated size's interval/kern-class tables
  // land in DRAM, glyph bitmaps stay on disk and are read on demand.
  const bool loadOk = file.isBundle ? font->loadBundle(file.path.c_str(), file.pointSize)
                                    : font->load(file.path.c_str());
  if (!loadOk) {
    LOG_ERR("SDMGR", "Failed to load %s", file.path.c_str());
    delete font;
    return 0;
  }

  int fontId = computeFontId(font->contentHash(), familyName, file.pointSize);
  // Guard against collision with built-in font IDs (astronomically unlikely
  // with FNV-1a hashes, but provides a safety net)
  if (renderer.getFontMap().count(fontId) != 0) {
    LOG_ERR("SDMGR", "Font ID %d collides with existing font, skipping %s", fontId, file.path.c_str());
    delete font;
    return 0;
  }
  renderer.registerSdCardFont(fontId, font);
  loaded_.push_back({font, fontId, file.pointSize});

  LOG_DBG("SDMGR", "Loaded %s size=%u id=%d styles=%u", file.path.c_str(), file.pointSize, fontId, font->styleCount());

  EpdFontFamily fontFamily(font->getEpdFont(0), font->getEpdFont(1), font->getEpdFont(2), font->getEpdFont(3));
  renderer.insertFont(fontId, fontFamily);
  return fontId;
}

bool SdCardFontManager::loadFamily(const SdCardFontFamilyInfo& family, GfxRenderer& renderer, uint8_t pointSize) {
  // Unload any previously loaded family first
  if (!loadedFamilyName_.empty()) {
    unloadAll(renderer);
  }

  const SdCardFontFileInfo* selected = family.findNearestSize(pointSize);
  if (!selected) {
    LOG_ERR("SDMGR", "Family %s has no files to load", family.name.c_str());
    return false;
  }

  if (loadFile(*selected, family.name.c_str(), renderer) == 0) {
    return false;
  }

  loadedFamilyName_ = family.name;
  loadedPointSize_ = selected->pointSize;
  loadedIsLight_ = false;  // 全量实例(ADVANCE_CACHE_LIMIT 条 advance 表 + SD 恢复)
  return true;
}

int SdCardFontManager::loadFamilyExtraSize(const SdCardFontFamilyInfo& family, GfxRenderer& renderer,
                                           uint8_t pointSize) {
  const SdCardFontFileInfo* file = family.findFile(pointSize);
  if (!file) return 0;  // family has no .cpfont at this exact size

  // Reuse an already-loaded font of the same size (e.g. when a reader size
  // happens to match a UI size) instead of double-loading the file.
  for (const auto& lf : loaded_) {
    if (lf.size == pointSize) return lf.fontId;
  }

  // [2026-11-27 ★内存回归修复★] 本函数只被 setupUiFallbacks 调用, 装的是【UI 回退实例】
  //   (14pt): 它只服务 UI 文案(菜单/弹窗/书名), 不承担正文排版。
  //   旧实现走【全量实例】(advance 表 768 条 = 6KB + 共享 merge scratch 6KB = 12KB 连续块,
  //   还额外做一次 SD advance 缓存恢复)。阅读态同时驻留"正文尺寸实例 + 本 UI 回退实例",
  //   两个全量实例 = 24KB 常驻连续块 —— 这是 2026-11-27 把 largest 压到 3.9KB 的元凶之一。
  //   改走 light 路径: advance 容量 192 条(表+scratch 合计 3KB) + 跳过 SD 恢复,
  //   与 2026-11-24 确立的"UI-only 页面用轻量实例"完全同款(见 loadFamilyUiOnly)。
  //   UI 文案只画 ~95 个 ASCII + 几十个汉字, 192 条绰绰有余; 超出容量走慢路径(SD 按字读),
  //   只是慢一点, 不崩、不影响出字。
  //   ⚠ 若 reader 尺寸恰好 == 本尺寸, 上面的去重循环已直接复用【正文全量实例】, 不走这里。
  return loadFile(*file, family.name.c_str(), renderer, /*lightAdvanceCache=*/true);
}

// [UI-only 精简加载·2026-11-24] 只装一个【精确尺寸】实例, 不装 reader 尺寸, 不装其它 UI 尺寸。
//   背景: loadFamily 装 reader 尺寸 + setupUiFallbacks 再装 14pt/16pt = 三个实例 ≈26KB;
//   而"只画 UI 文案"的页面(传书/扫码/设置)只需要 14pt 一个 → 精简后 ≈8KB。
//   精确匹配(findFile): UI 档位与 SD 实例 advance 口径必须一致, 就近取尺寸会逐字错位。
bool SdCardFontManager::loadFamilyUiOnly(const SdCardFontFamilyInfo& family, GfxRenderer& renderer,
                                          uint8_t pointSize) {
  // 已有家族在内存 → 先全卸, 避免两族并存吃双份(与 loadFamily 同策略)
  if (!loadedFamilyName_.empty()) {
    unloadAll(renderer);
  }

  const SdCardFontFileInfo* file = family.findFile(pointSize);
  if (!file) {
    LOG_ERR("SDMGR", "Family %s has no %u pt file (UI-only load needs exact size)",
            family.name.c_str(), pointSize);
    return false;
  }

  if (loadFile(*file, family.name.c_str(), renderer, /*lightAdvanceCache=*/true) == 0) {
    return false;
  }

  loadedFamilyName_ = family.name;
  loadedPointSize_ = file->pointSize;
  loadedIsLight_ = true;  // UI-only 轻量实例: advance 缓存 192 条 + 跳过 SD 恢复
  return true;
}

void SdCardFontManager::unloadAll(GfxRenderer& renderer) {
  // Drop UI CJK fallbacks before the SD fonts they point at are freed.
  renderer.clearFallbackFonts();
  renderer.clearSdCardFonts();
  for (auto& lf : loaded_) {
    renderer.removeFont(lf.fontId);
    delete lf.font;
  }
  loaded_.clear();
  loadedFamilyName_.clear();
  loadedPointSize_ = 0;
  loadedIsLight_ = false;
}

int SdCardFontManager::getFontId(const std::string& familyName) const {
  if (familyName != loadedFamilyName_ || loaded_.empty()) return 0;
  return loaded_.front().fontId;
}

// [2026-11-30 状态栏标题 14pt 固定] 按字号查已驻留实例(纯遍历 loaded_, 不碰 SD 不分配)。
//   loaded_ 内同一字号至多一个实例: loadFamilyExtraSize 按 size 去重, reader 主实例
//   与 UI 回退实例同字号时前者直接复用(见 loadFamilyExtraSize 去重循环)。
int SdCardFontManager::getLoadedFontIdAtSize(uint8_t pointSize) const {
  for (const auto& lf : loaded_) {
    if (lf.size == pointSize) return lf.fontId;
  }
  return 0;
}
