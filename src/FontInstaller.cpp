#include "FontInstaller.h"

#include <HalStorage.h>
#include <Logging.h>

#include <cctype>
#include <cstdlib>   // strtol(): 从 .cpfont 文件名解析字号(<Family>_<size>.cpfont)
#include <cstring>

#include "CrossPointSettings.h"
#include "util/TaskWatchdog.h"  // resetTaskWatchdogIfSubscribed(): 长拷贝期间喂 TWDT(2026-11-23 字体导入 crash 修复)

FontInstaller::FontInstaller(SdCardFontRegistry& registry) : registry_(registry) {}

bool FontInstaller::isValidFamilyName(const char* name) {
  if (name == nullptr || name[0] == '\0') return false;

  // Reject path traversal
  if (strstr(name, "..") != nullptr) return false;
  if (strchr(name, '/') != nullptr) return false;
  if (strchr(name, '\\') != nullptr) return false;

  // [2026-11-23 用户指令] 允许中文家族名(.font 文件按中文名激活, 如 "霞鹜文楷.font"):
  //   字节 >= 0x80 一律放行(UTF-8 多字节序列整体合法; SD FAT 支持中文长文件名);
  //   ASCII 区仍只允许 字母/数字/-/_ —— 空格、符号、控制字符照旧拒绝。
  //   字节序校验安全性: UTF-8 连续字节 0x80-0xBF 不会单独出现(文件名来自文件系统,
  //   本身就是合法 UTF-8), 逐字节 >=0x80 判定与整串 UTF-8 校验等价。
  for (const char* p = name; *p != '\0'; ++p) {
    const unsigned char c = static_cast<unsigned char>(*p);
    if (c >= 0x80) continue;  // UTF-8 多字节(中文等)
    if (!std::isalnum(c) && c != '-' && c != '_') {
      return false;
    }
  }
  return true;
}

bool FontInstaller::isValidCpfontFilename(const char* name) {
  if (name == nullptr || name[0] == '\0') return false;

  // Reject path separators / traversal up front. Anything that could escape
  // the family directory or refer to a different one is a hard reject.
  if (strstr(name, "..") != nullptr) return false;
  if (strchr(name, '/') != nullptr) return false;
  if (strchr(name, '\\') != nullptr) return false;

  // Must end with ".cpfont" exactly.
  static constexpr char kExt[] = ".cpfont";
  static constexpr size_t kExtLen = sizeof(kExt) - 1;
  size_t nameLen = strlen(name);
  if (nameLen <= kExtLen) return false;
  if (strcmp(name + nameLen - kExtLen, kExt) != 0) return false;

  // Basename (before .cpfont) must be alphanumeric + hyphen + underscore only.
  // No additional dots — keeps stray "Foo.cpfont.tmp"-style names out.
  size_t baseLen = nameLen - kExtLen;
  for (size_t i = 0; i < baseLen; ++i) {
    char c = name[i];
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') {
      return false;
    }
  }
  return true;
}

bool FontInstaller::isValidFontBundleFilename(const char* name) {
  if (name == nullptr || name[0] == '\0') return false;

  // Reject path separators / traversal up front (same rules as .cpfont).
  if (strstr(name, "..") != nullptr) return false;
  if (strchr(name, '/') != nullptr) return false;
  if (strchr(name, '\\') != nullptr) return false;

  // Must end with ".font" (a ".cpfont" name ends with "pfont", so it cannot
  // match this suffix test).
  static constexpr char kExt[] = ".font";
  static constexpr size_t kExtLen = sizeof(kExt) - 1;
  size_t nameLen = strlen(name);
  if (nameLen <= kExtLen) return false;
  if (strcmp(name + nameLen - kExtLen, kExt) != 0) return false;

  // Basename (before .font) must be alphanumeric + hyphen + underscore only.
  size_t baseLen = nameLen - kExtLen;
  for (size_t i = 0; i < baseLen; ++i) {
    char c = name[i];
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') {
      return false;
    }
  }
  return true;
}

bool FontInstaller::ensureFamilyDir(const char* familyName) {
  // Reuse the family's existing root if installed; otherwise pick the
  // default-write root (hidden if no roots exist yet).
  const char* root = SdCardFontRegistry::findFamilyRoot(familyName);
  if (!root) root = SdCardFontRegistry::defaultWriteRoot();

  if (!Storage.exists(root)) {
    if (!Storage.mkdir(root)) {
      LOG_ERR("FONT", "Failed to create fonts dir: %s", root);
      return false;
    }
  }

  char dirPath[160];
  snprintf(dirPath, sizeof(dirPath), "%s/%s", root, familyName);

  if (!Storage.exists(dirPath)) {
    if (!Storage.mkdir(dirPath)) {
      LOG_ERR("FONT", "Failed to create family dir: %s", dirPath);
      return false;
    }
  }
  return true;
}

bool FontInstaller::validateCpfontFile(const char* path) {
  HalFile file;
  if (!Storage.openFileForRead("FONT", path, file)) {
    LOG_ERR("FONT", "Cannot open for validation: %s", path);
    return false;
  }

  uint8_t magic[CPFONT_MAGIC_LEN];
  size_t bytesRead = file.read(magic, CPFONT_MAGIC_LEN);
  file.close();

  if (bytesRead < CPFONT_MAGIC_LEN) {
    LOG_ERR("FONT", "File too small: %s (%zu bytes)", path, bytesRead);
    return false;
  }

  if (memcmp(magic, "CPFONT\0\0", CPFONT_MAGIC_LEN) != 0) {
    LOG_ERR("FONT", "Bad magic in: %s", path);
    return false;
  }

  return true;
}

bool FontInstaller::validateFontBundleFile(const char* path) {
  HalFile file;
  if (!Storage.openFileForRead("FONT", path, file)) {
    LOG_ERR("FONT", "Cannot open for validation: %s", path);
    return false;
  }

  uint8_t hdr[CPBUNDLE_HEADER_LEN];
  const size_t bytesRead = file.read(hdr, CPBUNDLE_HEADER_LEN);
  file.close();

  if (bytesRead < CPBUNDLE_HEADER_LEN) {
    LOG_ERR("FONT", "Bundle too small: %s (%zu bytes)", path, bytesRead);
    return false;
  }
  if (memcmp(hdr, CPBUNDLE_MAGIC, CPBUNDLE_MAGIC_LEN) != 0) {
    LOG_ERR("FONT", "Bad bundle magic in: %s", path);
    return false;
  }
  // version u16 @8, sizeCount u16 @10 — same layout the loader validates.
  const uint16_t version = static_cast<uint16_t>(hdr[8] | (hdr[9] << 8));
  const uint16_t sizeCount = static_cast<uint16_t>(hdr[10] | (hdr[11] << 8));
  if (version != 1 || sizeCount == 0 || sizeCount > 64) {
    LOG_ERR("FONT", "Bad bundle version/count (v%u n%u): %s", version, sizeCount, path);
    return false;
  }
  return true;
}

void FontInstaller::buildFontPath(const char* family, const char* filename, char* outBuf, size_t outBufSize) {
  // Use the same root selection as ensureFamilyDir: existing install dir wins,
  // otherwise the default-write root.
  const char* root = SdCardFontRegistry::findFamilyRoot(family);
  if (!root) root = SdCardFontRegistry::defaultWriteRoot();
  snprintf(outBuf, outBufSize, "%s/%s/%s", root, family, filename);
}

FontInstaller::Error FontInstaller::deleteFamily(const char* familyName) {
  if (!isValidFamilyName(familyName)) {
    return Error::INVALID_FAMILY_NAME;
  }

  // A family may exist in either root (or, edge case, both). Remove from both.
  const char* roots[] = {SdCardFontRegistry::FONTS_DIR_HIDDEN, SdCardFontRegistry::FONTS_DIR_VISIBLE};
  bool removedAny = false;
  bool sawAny = false;
  for (const char* root : roots) {
    char dirPath[160];
    snprintf(dirPath, sizeof(dirPath), "%s/%s", root, familyName);
    if (!Storage.exists(dirPath)) continue;
    sawAny = true;
    if (!Storage.removeDir(dirPath)) {
      LOG_ERR("FONT", "Failed to remove family dir: %s", dirPath);
      return Error::SD_WRITE_ERROR;
    }
    removedAny = true;
  }

  if (!sawAny) {
    LOG_DBG("FONT", "Family not found in any fonts root: %s", familyName);
    return Error::OK;  // Already gone
  }
  (void)removedAny;

  // If this was the active font, clear the setting
  if (strcmp(SETTINGS.sdFontFamilyName, familyName) == 0) {
    SETTINGS.clearSdFontFamily();
    LOG_DBG("FONT", "Cleared active SD font (deleted family: %s)", familyName);
  }

  return Error::OK;
}

void FontInstaller::refreshRegistry() { registry_.discover(); }

FontInstaller::Error FontInstaller::importFromSd(const char* srcPath, std::string& outFamily) {
  const char* slash = strrchr(srcPath, '/');
  const char* baseName = slash ? slash + 1 : srcPath;

  // --- .font bundle 分支: 一个文件装整个家族的多字号容器 ---
  // 家族名 = 文件名去 ".font" 后的 stem; 内容合法性由 validateFontBundleFile
  // 的魔数/版本/sizeCount 校验兜底, 非法文件直接拒, 不污染受管目录。
  if (isValidFontBundleFilename(baseName)) {
    if (!validateFontBundleFile(srcPath)) {
      LOG_ERR("FONT", "Import rejected, bad .font bundle: %s", srcPath);
      return Error::INVALID_FILE;
    }
    static constexpr char kBundleExt[] = ".font";
    constexpr size_t kBundleExtLen = sizeof(kBundleExt) - 1;
    char stem[128];
    const size_t stemLen = strlen(baseName) - kBundleExtLen;
    if (stemLen == 0 || stemLen >= sizeof(stem)) return Error::INVALID_FILE;
    memcpy(stem, baseName, stemLen);
    stem[stemLen] = '\0';
    if (!isValidFamilyName(stem)) {
      LOG_ERR("FONT", "Import rejected, invalid bundle family name: %s", stem);
      return Error::INVALID_FILE;
    }
    return copyIntoManagedDir(srcPath, baseName, stem, outFamily);
  }

  // --- .cpfont 分支: 校验魔数, 家族名/字号从文件名解析 ---
  // 作用: validateCpfontFile(srcPath) -> bool, 校验源文件 8 字节魔数 "CPFONT\0\0" 是否合法
  //       (非 .cpfont / 损坏文件直接拒, 避免把垃圾拷进受管目录污染 discover())。
  if (!validateCpfontFile(srcPath)) {
    LOG_ERR("FONT", "Import rejected, bad .cpfont: %s", srcPath);
    return Error::INVALID_FILE;
  }

  // 解析 basename(末 '/' 之后)与家族名 + 字号: 与 SdCardFontRegistry::parseFilename 同规则 ——
  //   去 ".cpfont" 后缀, 取最后一个 '_' 之前的段为家族名, 之后为 1-255 十进制字号。
  //   discover() 用"目录名"当家族、用 "<Family>_<size>.cpfont" 当文件名, 故家族名必须与文件名前缀一致。
  static constexpr char kExt[] = ".cpfont";
  static constexpr size_t kExtLen = sizeof(kExt) - 1;
  const size_t baseLen = strlen(baseName);
  if (baseLen <= kExtLen) return Error::INVALID_FILE;
  if (strcmp(baseName + baseLen - kExtLen, kExt) != 0) return Error::INVALID_FILE;
  char stem[128];
  const size_t stemLen = baseLen - kExtLen;
  if (stemLen == 0 || stemLen >= sizeof(stem)) return Error::INVALID_FILE;
  memcpy(stem, baseName, stemLen);
  stem[stemLen] = '\0';
  char* lastUnderscore = strrchr(stem, '_');
  if (!lastUnderscore || lastUnderscore == stem) return Error::INVALID_FILE;
  const char* sizeStr = lastUnderscore + 1;
  char* endPtr = nullptr;
  const long sizeVal = strtol(sizeStr, &endPtr, 10);
  if (endPtr == sizeStr || *endPtr != '\0' || sizeVal < 1 || sizeVal > 255) {
    return Error::INVALID_FILE;
  }
  *lastUnderscore = '\0';  // stem 现在 = 家族名
  const char* family = stem;

  // 作用: isValidFamilyName(family) -> bool, 家族名须为字母数字 + '-' + '_'(不含路径分隔/遍历)。
  if (!isValidFamilyName(family)) {
    LOG_ERR("FONT", "Import rejected, invalid family name: %s", family);
    return Error::INVALID_FILE;
  }

  return copyIntoManagedDir(srcPath, baseName, family, outFamily);
}

FontInstaller::Error FontInstaller::copyIntoManagedDir(const char* srcPath, const char* baseName,
                                                       const char* family, std::string& outFamily) {
  // 作用: ensureFamilyDir(family) -> bool, 在 /.fonts(或既有 root)下建 /<family>/ 目录。
  if (!ensureFamilyDir(family)) {
    LOG_ERR("FONT", "Import failed, cannot create family dir: %s", family);
    return Error::SD_WRITE_ERROR;
  }

  char destPath[160];
  buildFontPath(family, baseName, destPath, sizeof(destPath));

  // 已导入过(同路径同尺寸)则跳过拷贝, 直接返回 OK(幂等, 避免重复 SD 写磨损)。
  {
    HalFile existing;
    if (Storage.openFileForRead("FONT", destPath, existing)) {
      const uint64_t existingSz = existing.fileSize64();
      existing.close();
      HalFile src;
      if (Storage.openFileForRead("FONT", srcPath, src)) {
        const uint64_t srcSz = src.fileSize64();
        src.close();
        if (existingSz == srcSz) {
          outFamily = family;
          LOG_DBG("FONT", "Import skipped, already present: %s", destPath);
          return Error::OK;
        }
      }
    }
  }

  // 作用: Storage.openFileForRead("FONT", srcPath, src) / openFileForWrite("FONT", destPath, dst)
  //       分别打开源与目的; 4KB 分块拷贝(字体文件可能数 MB, 不能一次读进堆)。
  HalFile src, dst;
  if (!Storage.openFileForRead("FONT", srcPath, src)) {
    LOG_ERR("FONT", "Import failed, cannot open src: %s", srcPath);
    return Error::INVALID_FILE;
  }
  if (!Storage.openFileForWrite("FONT", destPath, dst)) {
    LOG_ERR("FONT", "Import failed, cannot open dst: %s", destPath);
    src.close();
    return Error::SD_WRITE_ERROR;
  }

  uint8_t buf[4096];
  Error result = Error::OK;
  uint32_t chunks = 0;
  while (true) {
    const size_t n = src.read(buf, sizeof(buf));
    if (n == 0) break;
    const size_t written = dst.write(buf, n);
    if (written != n) {
      result = Error::SD_WRITE_ERROR;
      break;
    }
    // [2026-11-23 字体导入 TWDT crash 修复] 大 .font bundle 动辄 16-18MB, 4KB 分块拷贝
    //   全程跑在 loopTask 里(文件浏览器弹窗确认路径), 16MB @ SD 写速率 ≈ 10s+, 远超
    //   CONFIG_ESP_TASK_WDT_TIMEOUT_S=5 —— 真机实测确认切换字体必 abort 重启(与恢复出厂
    //   TWDT 同一类问题)。每 16 块(64KB)喂一次狗, 远小于 5s 窗口且几乎零开销。
    if ((++chunks & 0x0F) == 0) {
      resetTaskWatchdogIfSubscribed();
    }
  }
  src.close();
  dst.close();

  if (result != Error::OK) {
    // 作用: Storage.remove(destPath) 清理半截文件, 避免留下损坏 .cpfont 污染 discover()。
    Storage.remove(destPath);
    LOG_ERR("FONT", "Import failed during copy: %s", destPath);
    return result;
  }

  outFamily = family;
  LOG_DBG("FONT", "Imported font family '%s' -> %s", family, destPath);
  return Error::OK;
}

bool FontInstaller::isFamilyInstalled(const char* familyName) const {
  return registry_.findFamily(familyName) != nullptr;
}
