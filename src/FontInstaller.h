#pragma once

#include <SdCardFontRegistry.h>

#include <cstddef>
#include <cstdint>

/// Shared utility for font installation (device download + browser upload).
/// Handles directory creation, file validation, deletion, and registry refresh.
class FontInstaller {
 public:
  enum class Error {
    OK,
    INVALID_FAMILY_NAME,
    INVALID_FILE,
    SD_WRITE_ERROR,
    MAX_FAMILIES_REACHED,
  };

  explicit FontInstaller(SdCardFontRegistry& registry);

  /// Validate a family name: alphanumeric + hyphen + underscore only, no path traversal.
  static bool isValidFamilyName(const char* name);

  /// Validate a .cpfont filename: ends with ".cpfont", no path separators or
  /// traversal sequences, basename uses only alphanumeric + hyphen + underscore
  /// + dot (only as the extension separator). Rejects "../foo.cpfont" and
  /// "evil/foo.cpfont".
  static bool isValidCpfontFilename(const char* name);

  /// Validate a .font bundle filename: same rules as .cpfont but ending with
  /// ".font" (a multi-size bundle produced by tools/make_cpfont_bundle.py).
  static bool isValidFontBundleFilename(const char* name);

  /// Ensure /<root>/<family>/ exists, where <root> is /.fonts (preferred) or /fonts.
  /// Re-uses the existing root if the family is already installed; otherwise
  /// creates it under SdCardFontRegistry::defaultWriteRoot().
  bool ensureFamilyDir(const char* familyName);

  /// Validate a .cpfont file on disk (check magic bytes).
  bool validateCpfontFile(const char* path);

  /// Validate a .font bundle file on disk (magic "CPBUNDLE" + version 1 +
  /// sane sizeCount in the 16-byte header).
  bool validateFontBundleFile(const char* path);

  /// Build the full SD path for a font file.
  /// Writes "/<root>/<family>/<filename>" to outBuf, choosing <root> the same
  /// way ensureFamilyDir does (existing install dir, else default-write root).
  static void buildFontPath(const char* family, const char* filename, char* outBuf, size_t outBufSize);

  /// Delete a family directory and all .cpfont files in it.
  /// If the deleted family is the active reader font, clears the setting.
  Error deleteFamily(const char* familyName);

  /// Re-run registry discovery to pick up new/removed fonts.
  void refreshRegistry();

  /// Import a loose .cpfont or .font bundle from anywhere on the SD card into
  /// the managed font directory (/.fonts or /fonts). Extension decides the
  /// format: ".cpfont" parses family + size from the filename
  /// (<Family>_<size>.cpfont); ".font" is a multi-size bundle whose family
  /// comes from the filename stem (<Family>.font). Validates magic bytes, then
  /// copies the file into /<root>/<Family>/<basename>. Does NOT trigger
  /// registry re-discovery — the caller is responsible for
  /// markRegistryDirty()/refresh().
  /// 【入参】srcPath   —— 待导入的 .cpfont/.font 文件绝对路径(可位于 SD 任意目录, 不要求是受管目录);
  ///        outFamily —— 输出参数(std::string&), 成功后写入解析出的字体家族名, 供调用方提示/自动选中。
  /// 【返回值】Error::OK 表示成功落盘; INVALID_FILE=文件非法(扩展名/魔数/家族名/字号不符);
  ///        SD_WRITE_ERROR=建目录或拷贝失败(含 SD 满); MAX_FAMILIES_REACHED 此处不使用。
  Error importFromSd(const char* srcPath, std::string& outFamily);

  /// Check whether a family name already exists in the registry.
  bool isFamilyInstalled(const char* familyName) const;

 private:
  SdCardFontRegistry& registry_;

  static constexpr const char* CPFONT_MAGIC = "CPFONT\0";
  static constexpr size_t CPFONT_MAGIC_LEN = 8;
  // .font bundle header layout (must match SdCardFont.cpp / the packer):
  // magic(8) + version(2) + sizeCount(2) + reserved(4).
  static constexpr const char* CPBUNDLE_MAGIC = "CPBUNDLE";
  static constexpr size_t CPBUNDLE_MAGIC_LEN = 8;
  static constexpr size_t CPBUNDLE_HEADER_LEN = 16;

  /// Shared tail of importFromSd: family name already resolved + validated.
  /// Creates the family dir, skips the copy if an identical file is already
  /// installed (idempotent), otherwise copies in 4KB chunks and removes the
  /// destination on failure. On success sets outFamily and returns OK.
  Error copyIntoManagedDir(const char* srcPath, const char* baseName, const char* family,
                           std::string& outFamily);
};
