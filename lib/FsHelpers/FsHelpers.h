#pragma once
#include <WString.h>

#include <string>
#include <string_view>
#include <vector>

namespace FsHelpers {

std::string decodeUriEscapes(const std::string& path);

std::string normalisePath(const std::string& path);

// Numeric-aware, case-insensitive comparison ("2" < "10"). Returns true when str1 orders
// before str2. Same ordering sortFileList applies within the file/directory groups.
bool naturalLess(const std::string& str1, const std::string& str2);

void sortFileList(std::vector<std::string>& strs);

/**
 * Check if the given filename ends with the specified extension (case-insensitive).
 */
bool checkFileExtension(std::string_view fileName, const char* extension);
inline bool checkFileExtension(const String& fileName, const char* extension) {
  return checkFileExtension(std::string_view{fileName.c_str(), fileName.length()}, extension);
}

// Check for either .jpg or .jpeg extension (case-insensitive)
bool hasJpgExtension(std::string_view fileName);
inline bool hasJpgExtension(const String& fileName) {
  return hasJpgExtension(std::string_view{fileName.c_str(), fileName.length()});
}

// Check for .png extension (case-insensitive)
bool hasPngExtension(std::string_view fileName);
inline bool hasPngExtension(const String& fileName) {
  return hasPngExtension(std::string_view{fileName.c_str(), fileName.length()});
}

// Check for .bmp extension (case-insensitive)
bool hasBmpExtension(std::string_view fileName);

// Check for .gif extension (case-insensitive)
bool hasGifExtension(std::string_view fileName);
inline bool hasGifExtension(const String& fileName) {
  return hasGifExtension(std::string_view{fileName.c_str(), fileName.length()});
}

// Check for .epub extension (case-insensitive)
bool hasEpubExtension(std::string_view fileName);
inline bool hasEpubExtension(const String& fileName) {
  return hasEpubExtension(std::string_view{fileName.c_str(), fileName.length()});
}

// Check for .mobi extension (case-insensitive)
bool hasMobiExtension(std::string_view fileName);
inline bool hasMobiExtension(const String& fileName) {
  return hasMobiExtension(std::string_view{fileName.c_str(), fileName.length()});
}

// Check for either .xtc or .xtch extension (case-insensitive)
bool hasXtcExtension(std::string_view fileName);

// Check for .txt extension (case-insensitive)
bool hasTxtExtension(std::string_view fileName);
inline bool hasTxtExtension(const String& fileName) {
  return hasTxtExtension(std::string_view{fileName.c_str(), fileName.length()});
}

// Check for .md extension (case-insensitive)
bool hasMarkdownExtension(std::string_view fileName);

// Check for .pdf extension (case-insensitive)
//   【为什么单独加】PDF 走独立的 PdfReaderActivity(保版式渲染), 不能落进"未知扩展名一律当
//   EPUB"的兜底分支 —— 那样会被 Epub 加载器判为非法 zip 而打不开。
bool hasPdfExtension(std::string_view fileName);
inline bool hasPdfExtension(const String& fileName) {
  return hasPdfExtension(std::string_view{fileName.c_str(), fileName.length()});
}

// Check for .css extension (case-insensitive)
bool hasCssExtension(std::string_view fileName);
inline bool hasCssExtension(const String& fileName) {
  return hasCssExtension(std::string_view{fileName.c_str(), fileName.length()});
}

// Check for .cpfont extension (case-insensitive)
//   【为什么单独加】.cpfont 是 crosspoint 自定义打包字体格式(非书), 文件浏览器用它识别"可导入字体",
//   与 .epub/.pdf 等"可打开"扩展名门控区分: 选中后弹"导入字体"菜单项而非"打开"(见 FileBrowserActivity)。
bool hasCpfontExtension(std::string_view fileName);
inline bool hasCpfontExtension(const String& fileName) {
  return hasCpfontExtension(std::string_view{fileName.c_str(), fileName.length()});
}
// Check for .font extension (case-insensitive) — multi-size font bundle
//   (tools/make_cpfont_bundle.py 产物, 一个文件装整个家族的所有字号)。
//   文件浏览器与 .cpfont 同等对待: 选中即"导入字体"(见 FileBrowserActivity)。
//   注意 ".cpfont" 以 "pfont" 结尾, 不会被 ".font" 后缀测试误命中。
bool hasFontBundleExtension(std::string_view fileName);
inline bool hasFontBundleExtension(const String& fileName) {
  return hasFontBundleExtension(std::string_view{fileName.c_str(), fileName.length()});
}
std::string extractFolderPath(const std::string& filePath);

/**
 * Sanitize a filename/path component for FAT32 in a caller-provided buffer.
 * Replaces invalid path characters, spaces, and control characters with '-'.
 */
void sanitizePathComponentForFat32(const char* input, char* output, size_t maxLen);

}  // namespace FsHelpers
