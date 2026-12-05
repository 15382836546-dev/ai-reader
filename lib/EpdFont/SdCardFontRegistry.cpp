#include "SdCardFontRegistry.h"

#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <cstring>

// --- SdCardFontFamilyInfo helpers ---

const SdCardFontFileInfo* SdCardFontFamilyInfo::findFile(uint8_t size, uint8_t style) const {
  for (const auto& f : files) {
    if (f.pointSize == size && f.style == style) return &f;
  }
  return nullptr;
}

const SdCardFontFileInfo* SdCardFontFamilyInfo::findNearestSize(const uint8_t pointSize, const uint8_t style) const {
  // The reader stores an actual point size, so an exact match is the norm and
  // falls out of the delta search below (delta 0). The search only matters when
  // the size was carried over from a family that ships different sizes; the
  // caller then persists the snapped size (SdCardFontSystem::ensureLoaded).
  const SdCardFontFileInfo* best = nullptr;
  uint8_t bestDelta = 255;
  for (const auto& f : files) {
    if (f.style != style) continue;
    const uint8_t delta = f.pointSize > pointSize ? f.pointSize - pointSize : pointSize - f.pointSize;
    // Ties resolve to the smaller size, matching snapToNearestPointSize().
    if (!best || delta < bestDelta || (delta == bestDelta && f.pointSize < best->pointSize)) {
      best = &f;
      bestDelta = delta;
    }
  }
  return best;
}

bool SdCardFontFamilyInfo::hasSize(uint8_t size) const {
  for (const auto& f : files) {
    if (f.pointSize == size) return true;
  }
  return false;
}

std::vector<uint8_t> SdCardFontFamilyInfo::availableSizes() const {
  std::vector<uint8_t> sizes;
  for (const auto& f : files) {
    bool found = false;
    for (uint8_t s : sizes) {
      if (s == f.pointSize) {
        found = true;
        break;
      }
    }
    if (!found) sizes.push_back(f.pointSize);
  }
  std::sort(sizes.begin(), sizes.end());
  return sizes;
}

// --- SdCardFontRegistry ---

bool SdCardFontRegistry::parseFilename(const char* filename, uint8_t& size, uint8_t& style) {
  // V4 naming: <name>_<size>.cpfont (e.g. Bookerly-SD_14.cpfont)
  // Use an ends-with check rather than strstr() so that in-progress downloads
  // like "Foo_14.cpfont.tmp" or backups like "Foo_14.cpfont~" aren't accepted.
  static constexpr char kExt[] = ".cpfont";
  static constexpr size_t kExtLen = sizeof(kExt) - 1;
  const size_t nameLen = strlen(filename);
  if (nameLen <= kExtLen) return false;
  if (strcmp(filename + nameLen - kExtLen, kExt) != 0) return false;
  const char* ext = filename + nameLen - kExtLen;

  size_t baseLen = ext - filename;
  if (baseLen == 0 || baseLen > 127) return false;

  char base[128];
  memcpy(base, filename, baseLen);
  base[baseLen] = '\0';

  char* lastUnderscore = strrchr(base, '_');
  if (!lastUnderscore || lastUnderscore == base) return false;

  const char* sizeStr = lastUnderscore + 1;
  char* endPtr;
  long sizeVal = strtol(sizeStr, &endPtr, 10);
  if (endPtr == sizeStr || *endPtr != '\0' || sizeVal < 1 || sizeVal > 255) return false;
  size = static_cast<uint8_t>(sizeVal);
  // V4 .cpfont files bundle every style (regular/bold/italic/bold-italic) into
  // one file, so style is always 0 at the registry level. The per-style
  // bitstream is selected later by SdCardFont::getEpdFont(style). The `style`
  // field in SdCardFontFileInfo is reserved for future formats that split
  // styles across files; scanDirectory() defends against accidental
  // (pointSize, style) collisions in that scenario.
  style = 0;
  return true;
}

// .font bundle (multi-size container) constants — must match SdCardFont.cpp
// and tools/make_cpfont_bundle.py. Bundle files are named "<Family>.font" and
// live inside the family directory next to (or instead of) loose .cpfont files.
namespace {
constexpr char CPBUNDLE_MAGIC[8] = {'C', 'P', 'B', 'U', 'N', 'D', 'L', 'E'};
constexpr uint32_t CPBUNDLE_HEADER_SIZE = 16;   // magic(8) + version(2) + sizeCount(2) + reserved(4)
constexpr uint32_t CPBUNDLE_TOC_ENTRY_SIZE = 8; // pointSize(1) + pad(3) + sectionBase(4)
constexpr uint32_t CPBUNDLE_MAX_SIZES = 64;

inline uint16_t bundleReadU16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
inline uint32_t bundleReadU32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// True when filename ends with ".font" but not ".cpfont" (a ".cpfont" name ends
// with "pfont", so the plain ends-with test already excludes it).
bool hasBundleExtension(const char* filename) {
  static constexpr char kExt[] = ".font";
  static constexpr size_t kExtLen = sizeof(kExt) - 1;
  const size_t len = strlen(filename);
  return len > kExtLen && strcmp(filename + len - kExtLen, kExt) == 0;
}

// Read a .font bundle's header + size TOC and append one virtual
// SdCardFontFileInfo per contained size (same path, isBundle=true). A single
// small header read at discovery time — the size sections themselves are only
// touched when the family is loaded.
// 【入参】path —— bundle 文件绝对路径; out —— 追加目标。
// 【返回值】bool —— 至少登记了一个合法字号段。
bool readBundleSizes(const char* path, std::vector<SdCardFontFileInfo>& out) {
  HalFile file;
  if (!Storage.openFileForRead("SDREG", path, file)) {
    LOG_ERR("SDREG", "Cannot open bundle: %s", path);
    return false;
  }

  uint8_t hdr[CPBUNDLE_HEADER_SIZE];
  if (file.read(hdr, CPBUNDLE_HEADER_SIZE) != CPBUNDLE_HEADER_SIZE) {
    // 打印卡上文件实际字节数: 正常 bundle 远大于 16B, 读不满头基本=拷贝中断/0 字节残片。
    LOG_ERR("SDREG", "Bundle too small: %s (size=%llu bytes)", path,
            static_cast<unsigned long long>(file.fileSize64()));
    file.close();
    return false;
  }
  if (memcmp(hdr, CPBUNDLE_MAGIC, 8) != 0) {
    LOG_ERR("SDREG", "Bad bundle magic: %s", path);
    file.close();
    return false;
  }
  const uint16_t version = bundleReadU16(hdr + 8);
  const uint16_t sizeCount = bundleReadU16(hdr + 10);
  if (version != 1 || sizeCount == 0 || sizeCount > CPBUNDLE_MAX_SIZES) {
    LOG_ERR("SDREG", "Bad bundle version/count (v%u n%u): %s", version, sizeCount, path);
    file.close();
    return false;
  }
  const uint64_t fileSize = file.fileSize64();

  bool any = false;
  for (uint16_t i = 0; i < sizeCount; i++) {
    uint8_t toc[CPBUNDLE_TOC_ENTRY_SIZE];
    if (file.read(toc, CPBUNDLE_TOC_ENTRY_SIZE) != CPBUNDLE_TOC_ENTRY_SIZE) {
      LOG_ERR("SDREG", "Truncated bundle size TOC %u: %s", i, path);
      break;
    }
    const uint8_t size = toc[0];
    const uint32_t base = bundleReadU32(toc + 4);
    if (size < 1 || base == 0 || base >= fileSize) {
      LOG_ERR("SDREG", "Bad bundle TOC entry %u (size=%u base=%u): %s", i, size, base, path);
      continue;
    }
    bool duplicate = false;
    for (const auto& existing : out) {
      if (existing.isBundle && existing.pointSize == size) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) {
      LOG_ERR("SDREG", "Duplicate size %u in bundle %s — skipping", size, path);
      continue;
    }
    SdCardFontFileInfo info;
    info.path = path;
    info.pointSize = size;
    info.style = 0;
    info.isBundle = true;
    out.push_back(std::move(info));
    any = true;
  }
  file.close();
  return any;
}
}  // namespace

void SdCardFontRegistry::scanDirectory(const char* dirPath, SdCardFontFamilyInfo& family) {
  HalFile dir = Storage.open(dirPath);
  if (!dir || !dir.isDirectory()) return;

  // Loose .cpfont entries and bundle-derived virtual entries are collected
  // separately: a family directory holding a valid .font bundle uses the
  // bundle and ignores the loose files (single source of truth; mixed content
  // is almost always a half-migration, so warn loudly).
  std::vector<SdCardFontFileInfo> loose;
  std::vector<SdCardFontFileInfo> bundle;
  bool bundleValid = false;

  char nameBuffer[128];
  while (true) {
    HalFile entry = dir.openNextFile();
    if (!entry) break;
    if (entry.isDirectory()) {
      entry.close();
      continue;
    }

    entry.getName(nameBuffer, sizeof(nameBuffer));
    entry.close();

    // Skip macOS resource fork files (._*) and other hidden files. A bundle
    // named "<Family>.font" does not start with '.', so it survives this.
    if (nameBuffer[0] == '.' || nameBuffer[0] == '_') continue;

    if (hasBundleExtension(nameBuffer)) {
      const std::string bundlePath = std::string(dirPath) + "/" + nameBuffer;
      if (readBundleSizes(bundlePath.c_str(), bundle)) {
        bundleValid = true;
      }
      continue;
    }

    uint8_t size, style;
    if (!parseFilename(nameBuffer, size, style)) continue;

    // Reject duplicate (pointSize, style) entries in the same family. With
    // v4's bundle-everything design parseFilename always returns style=0, so
    // two files at the same size in the same family would silently shadow
    // each other in findFile(). Skip the duplicate and warn.
    bool duplicate = false;
    for (const auto& existing : loose) {
      if (existing.pointSize == size && existing.style == style) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) {
      LOG_ERR("SDREG", "Duplicate font %s in %s — skipping", nameBuffer, dirPath);
      continue;
    }

    SdCardFontFileInfo info;
    info.path = std::string(dirPath) + "/" + nameBuffer;
    info.pointSize = size;
    info.style = style;
    info.isBundle = false;
    loose.push_back(std::move(info));
  }

  if (bundleValid) {
    if (!loose.empty()) {
      LOG_INF("SDREG", "%s: bundle present — ignoring %u loose .cpfont file(s)", family.name.c_str(),
              static_cast<unsigned>(loose.size()));
    }
    family.files = std::move(bundle);
  } else {
    family.files = std::move(loose);
  }
}

// Scan a single root (e.g. "/.fonts") and append its families to `out`.
// Skips families whose names already exist in `out` (de-duplicates between
// the hidden and visible roots — first scan wins).
void SdCardFontRegistry::scanRoot(const char* rootPath, std::vector<SdCardFontFamilyInfo>& out) {
  HalFile root = Storage.open(rootPath);
  if (!root) {
    LOG_DBG("SDREG", "Fonts directory not found: %s", rootPath);
    return;
  }
  if (!root.isDirectory()) {
    LOG_ERR("SDREG", "Fonts path is not a directory: %s", rootPath);
    return;
  }

  char nameBuffer[128];
  while (true) {
    HalFile entry = root.openNextFile();
    if (!entry) break;
    if (entry.isDirectory()) {
      entry.getName(nameBuffer, sizeof(nameBuffer));
      entry.close();

      // Skip hidden/system directories inside the root (macOS ._*, .Trashes, etc.)
      if (nameBuffer[0] == '.' || nameBuffer[0] == '_') continue;

      // De-dup by family name across roots.
      bool exists = false;
      for (const auto& fam : out) {
        if (fam.name == nameBuffer) {
          exists = true;
          break;
        }
      }
      if (exists) continue;

      SdCardFontFamilyInfo family;
      family.name = nameBuffer;
      std::string subDirPath = std::string(rootPath) + "/" + nameBuffer;
      SdCardFontRegistry::scanDirectory(subDirPath.c_str(), family);

      if (!family.files.empty()) {
        out.push_back(std::move(family));
        LOG_DBG("SDREG", "Found family: %s (%d files) in %s", out.back().name.c_str(),
                static_cast<int>(out.back().files.size()), rootPath);
      }
    } else {
      entry.close();
    }
  }
}

bool SdCardFontRegistry::discover() {
  families_.clear();
  families_.reserve(MAX_SD_FAMILIES);

  // Hidden root is scanned first so it wins on name collisions, matching the
  // sleep-folder pattern (/.sleep preferred over /sleep).
  scanRoot(FONTS_DIR_HIDDEN, families_);
  scanRoot(FONTS_DIR_VISIBLE, families_);

  // Sort families alphabetically
  std::sort(families_.begin(), families_.end(),
            [](const SdCardFontFamilyInfo& a, const SdCardFontFamilyInfo& b) { return a.name < b.name; });

  // Cap at MAX_SD_FAMILIES
  if (static_cast<int>(families_.size()) > MAX_SD_FAMILIES) {
    families_.resize(MAX_SD_FAMILIES);
  }

  LOG_DBG("SDREG", "Discovery complete: %d families", static_cast<int>(families_.size()));
  return !families_.empty();
}

bool SdCardFontRegistry::injectFamilyFromPath(const char* familyName, const char* path) {
  // [2026-11-23 路径直达] 原地激活: 文件留在 SD 任意目录, 以虚拟家族条目进注册表。
  if (familyName == nullptr || familyName[0] == '\0' || path == nullptr || path[0] == '\0') return false;
  // 同名家族已在受管目录扫描命中 → 受管副本优先, 跳过注入(避免双条目打架)。
  if (findFamily(familyName) != nullptr) return false;

  // 路径按扩展名分流: ".font" bundle / ".cpfont" 散装
  const size_t len = strlen(path);
  static constexpr char kBundleExt[] = ".font";
  constexpr size_t kBundleExtLen = sizeof(kBundleExt) - 1;
  SdCardFontFamilyInfo family;
  family.name = familyName;
  bool ok = false;
  if (len > kBundleExtLen && strcmp(path + len - kBundleExtLen, kBundleExt) == 0) {
    // bundle: 读头生成每字号虚拟条目(readBundleSizes 内含魔数/版本/边界校验)
    ok = readBundleSizes(path, family.files);
  } else {
    // 散装 .cpfont: 文件名必须符合 <Family>_<size>.cpfont 才能解析出字号
    const char* slash = strrchr(path, '/');
    const char* base = slash ? slash + 1 : path;
    uint8_t size, style;
    if (parseFilename(base, size, style)) {
      SdCardFontFileInfo info;
      info.path = path;
      info.pointSize = size;
      info.style = style;
      info.isBundle = false;
      family.files.push_back(std::move(info));
      ok = true;
    } else {
      LOG_ERR("SDREG", "Path font bad name (want <Family>_<size>.cpfont): %s", path);
    }
  }
  if (!ok || family.files.empty()) return false;

  families_.push_back(std::move(family));
  // 注入条目不参与字母排序重排: 追加在尾部即可, findFamily 是线性查找。
  LOG_DBG("SDREG", "Injected path-activated family: %s (%s)", familyName, path);
  return true;
}

const char* SdCardFontRegistry::findFamilyRoot(const char* familyName) {
  if (!familyName || !*familyName) return nullptr;
  char path[160];
  snprintf(path, sizeof(path), "%s/%s", FONTS_DIR_HIDDEN, familyName);
  if (Storage.exists(path)) return FONTS_DIR_HIDDEN;
  snprintf(path, sizeof(path), "%s/%s", FONTS_DIR_VISIBLE, familyName);
  if (Storage.exists(path)) return FONTS_DIR_VISIBLE;
  return nullptr;
}

const char* SdCardFontRegistry::defaultWriteRoot() {
  // If exactly one of the roots already exists, keep using it. Otherwise
  // (neither exists, or both exist) prefer the hidden root for new installs.
  bool hiddenExists = Storage.exists(FONTS_DIR_HIDDEN);
  bool visibleExists = Storage.exists(FONTS_DIR_VISIBLE);
  if (hiddenExists) return FONTS_DIR_HIDDEN;
  if (visibleExists) return FONTS_DIR_VISIBLE;
  return FONTS_DIR_HIDDEN;
}

const SdCardFontFamilyInfo* SdCardFontRegistry::findFamily(const std::string& name) const {
  for (const auto& f : families_) {
    if (f.name == name) return &f;
  }
  return nullptr;
}

int SdCardFontRegistry::getFamilyIndex(const std::string& name) const {
  for (int i = 0; i < static_cast<int>(families_.size()); i++) {
    if (families_[i].name == name) return i;
  }
  return -1;
}
