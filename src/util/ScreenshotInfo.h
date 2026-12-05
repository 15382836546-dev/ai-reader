#pragma once
#include <cstdint>

struct ScreenshotInfo {
  // Pdf 后缀由 PdfReaderActivity 使用(保版式渲染, 与 Xtc 的"预渲染页位图"不同源)。
  enum class ReaderType : uint8_t { None, Epub, Txt, Xtc, Pdf };
  ReaderType readerType = ReaderType::None;
  char title[64] = {};      // Sanitized, truncated book title (null-terminated)
  int spineIndex = -1;      // EPUB only: current spine/chapter index
  int currentPage = 0;      // 1-based page number
  int totalPages = 0;       // Total pages in chapter (EPUB) or book (TXT/XTC)
  int progressPercent = 0;  // 0-100 whole-book progress
  // [2026-10-16] 图书自身目录(截图落地处): 各阅读器 getScreenshotInfo() 填 epub/pdf/txt/xtc 的
  //   getPath() 父目录(FsHelpers::extractFolderPath 取文件所在文件夹)。非空时截图存此目录,
  //   而非旧的 /screenshots/<书名>/。extractFolderPath 在根目录也返回 "/", 故实际永不为空。
  char directory[192] = {};
};
