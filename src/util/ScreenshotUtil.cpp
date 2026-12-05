#include "ScreenshotUtil.h"

#include <Arduino.h>
#include <BitmapHelpers.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <Logging.h>

#include <cstring>
#include <string>
#include <vector>

#include "Bitmap.h"  // Required for BmpHeader struct definition
#include "activities/Activity.h"

void ScreenshotUtil::buildFilename(const ScreenshotInfo& info, char* buf, size_t bufSize) {
  const unsigned long ts = millis();

  // [2026-10-16] 优先存到"图书自身目录": 各阅读器 getScreenshotInfo() 已把图书目录填进 info.directory
  //   (epub/pdf/txt/xtc 的 getPath() 父目录, 见 FsHelpers::extractFolderPath)。非空时直接落该目录,
  //   不再套 /screenshots/<书名>/ 子目录。理论上 extractFolderPath 永不为空(根目录也返回 "/")。
  if (info.directory[0] != '\0') {
    char sanitizedTitle[64];
    FsHelpers::sanitizePathComponentForFat32(info.title, sanitizedTitle, sizeof(sanitizedTitle));
    int pct = info.progressPercent;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    const int chapterNum = info.spineIndex + 1;
    char base[128];
    if (info.readerType == ScreenshotInfo::ReaderType::Epub && info.spineIndex >= 0) {
      snprintf(base, sizeof(base), "%s_ch%d_p%d_%dpct_%lu.bmp", sanitizedTitle, chapterNum, info.currentPage, pct, ts);
    } else {
      snprintf(base, sizeof(base), "%s_p%d_%dpct_%lu.bmp", sanitizedTitle, info.currentPage, pct, ts);
    }
    // 拼 "<目录>/<文件名>"; 超过 FAT32 255 字节上限则回退兜底路径, 保证截图总有地方落盘(不静默失败)
    const int need = snprintf(buf, bufSize, "%s/%s", info.directory, base);
    if ((size_t)need >= bufSize || need > 255) {
      snprintf(buf, bufSize, "/screenshots/screenshot-%lu.bmp", ts);
    }
    return;
  }

  if (info.readerType == ScreenshotInfo::ReaderType::None || info.title[0] == '\0') {
    snprintf(buf, bufSize, "/screenshots/screenshot-%lu.bmp", ts);
    return;
  }

  char sanitizedTitle[64];
  FsHelpers::sanitizePathComponentForFat32(info.title, sanitizedTitle, sizeof(sanitizedTitle));
  if (sanitizedTitle[0] == '\0') {
    snprintf(buf, bufSize, "/screenshots/screenshot-%lu.bmp", ts);
    return;
  }

  int pct = info.progressPercent;
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;

  // Display spine index as 1-based for user-facing filenames
  const int chapterNum = info.spineIndex + 1;

  if (info.readerType == ScreenshotInfo::ReaderType::Epub && info.spineIndex >= 0) {
    snprintf(buf, bufSize, "/screenshots/%s/%s_ch%d_p%d_%dpct_%lu.bmp", sanitizedTitle, sanitizedTitle, chapterNum,
             info.currentPage, pct, ts);
  } else {
    snprintf(buf, bufSize, "/screenshots/%s/%s_p%d_%dpct_%lu.bmp", sanitizedTitle, sanitizedTitle, info.currentPage,
             pct, ts);
  }

  // Truncate title if total path exceeds FAT32 limit
  if (strlen(buf) > 255) {
    size_t titleLen = strlen(sanitizedTitle);
    size_t overhead = strlen(buf) - 2 * titleLen;
    if (overhead < 255) {
      size_t maxTitleLen = (255 - overhead) / 2;
      // Walk back to a valid UTF-8 boundary to avoid corrupting multibyte characters
      while (maxTitleLen > 0 && (sanitizedTitle[maxTitleLen] & 0xC0) == 0x80) {
        maxTitleLen--;
      }
      sanitizedTitle[maxTitleLen] = '\0';
      if (info.readerType == ScreenshotInfo::ReaderType::Epub && info.spineIndex >= 0) {
        snprintf(buf, bufSize, "/screenshots/%s/%s_ch%d_p%d_%dpct_%lu.bmp", sanitizedTitle, sanitizedTitle, chapterNum,
                 info.currentPage, pct, ts);
      } else {
        snprintf(buf, bufSize, "/screenshots/%s/%s_p%d_%dpct_%lu.bmp", sanitizedTitle, sanitizedTitle, info.currentPage,
                 pct, ts);
      }
    } else {
      snprintf(buf, bufSize, "/screenshots/screenshot-%lu.bmp", ts);
    }
  }
}

std::string ScreenshotUtil::takeScreenshot(GfxRenderer& renderer) {
  const uint8_t* fb = renderer.getFrameBuffer();
  if (!fb) {
    LOG_ERR("SCR", "Framebuffer not available");
    return "";
  }

  ScreenshotInfo info = activityManager.getScreenshotInfo();
  char filename[256];
  buildFilename(info, filename, sizeof(filename));

  bool saved = saveFramebufferAsBmp(filename, fb, renderer.getDisplayWidth(), renderer.getDisplayHeight());
  if (!saved) {
    LOG_ERR("SCR", "Failed to save screenshot");
    return "";
  }

  LOG_DBG("SCR", "Screenshot saved to %s", filename);

  // Display a border around the screen to indicate a screenshot was taken
  if (renderer.storeBwBuffer()) {
    int marginTop, marginRight, marginBottom, marginLeft;
    renderer.getOrientedViewableTRBL(&marginTop, &marginRight, &marginBottom, &marginLeft);
    int width = renderer.getScreenWidth() - marginLeft - marginRight - 1;
    int height = renderer.getScreenHeight() - marginTop - marginBottom - 1;
    // Add extra margin to the border to make it more visible
    renderer.drawRect(marginLeft + 1, marginTop + 1, width - 2, height - 2, 2, true);
    renderer.displayBuffer();
    delay(1000);
    renderer.restoreBwBuffer();
    renderer.displayBuffer(HalDisplay::RefreshMode::HALF_REFRESH);
  }

  return std::string(filename);
}

bool ScreenshotUtil::saveFramebufferAsBmp(const char* filename, const uint8_t* framebuffer, int width, int height) {
  if (!framebuffer) {
    return false;
  }

  // Note: the width and height, we rotate the image 90d counter-clockwise to match the default display orientation
  int phyWidth = height;
  int phyHeight = width;

  std::string path(filename);
  size_t last_slash = path.find_last_of('/');
  if (last_slash != std::string::npos) {
    std::string dir = path.substr(0, last_slash);
    if (!Storage.exists(dir.c_str())) {
      if (!Storage.mkdir(dir.c_str())) {
        return false;
      }
    }
  }

  HalFile file;
  if (!Storage.openFileForWrite("SCR", filename, file)) {
    LOG_ERR("SCR", "Failed to save screenshot");
    return false;
  }

  BmpHeader header;

  createBmpHeader(&header, phyWidth, phyHeight, BmpRowOrder::BottomUp);

  bool write_error = false;
  if (file.write(reinterpret_cast<uint8_t*>(&header), sizeof(header)) != sizeof(header)) {
    write_error = true;
  }

  if (write_error) {
    // Explicitly close() file before calling Storage.remove()
    file.close();
    Storage.remove(filename);
    return false;
  }

  const uint32_t rowSizePadded = (phyWidth + 31) / 32 * 4;
  // [2026-10-17 e39p1 修复] 原 68 是按旧 X3 面板(高 528px)定的: (528+31)/32*4 = 68。
  //   e39p1 面板 768x552, saveFramebufferAsBmp 收到 (width=768, height=552), 旋转后 phyWidth=552
  //   → rowSizePadded = (552+31)/32*4 = 72 > 68 → "Row size 72 exceeds buffer capacity" → 截图失败(SD 无文件)。
  //   改为 96: 覆盖 phyWidth ≤ 768px(e39p1 需 72; e39p1_42 的 800x480 → phyWidth=480 需 60)。
  //   代价仅栈上 rowBuffer 68→96 字节(+28, 局部数组不入 .bss, 不影响 DRAM total 铁律)。
  constexpr size_t kMaxRowSize = 96;
  if (rowSizePadded > kMaxRowSize) {
    LOG_ERR("SCR", "Row size %u exceeds buffer capacity", rowSizePadded);
    // Explicitly close() file before calling Storage.remove()
    file.close();
    Storage.remove(filename);
    return false;
  }

  // rotate the image 90d counter-clockwise on-the-fly while writing to save memory
  uint8_t rowBuffer[kMaxRowSize];
  memset(rowBuffer, 0, rowSizePadded);

  for (int outY = 0; outY < phyHeight; outY++) {
    for (int outX = 0; outX < phyWidth; outX++) {
      // 90d counter-clockwise: source (srcX, srcY)
      // BMP rows are bottom-to-top, so outY=0 is the bottom of the displayed image
      int srcX = width - 1 - outY;     // phyHeight == width
      int srcY = phyWidth - 1 - outX;  // phyWidth == height
      int fbIndex = srcY * (width / 8) + (srcX / 8);
      uint8_t pixel = (framebuffer[fbIndex] >> (7 - (srcX % 8))) & 0x01;
      rowBuffer[outX / 8] |= pixel << (7 - (outX % 8));
    }
    if (file.write(rowBuffer, rowSizePadded) != rowSizePadded) {
      write_error = true;
      break;
    }
    memset(rowBuffer, 0, rowSizePadded);  // Clear the buffer for the next row
  }

  // Explicitly close() file before calling Storage.remove()
  file.close();

  if (write_error) {
    Storage.remove(filename);
    return false;
  }

  return true;
}

bool ScreenshotUtil::encodeBmpToMemory(const uint8_t* framebuffer, int width, int height, std::vector<uint8_t>& out) {
  if (!framebuffer) {
    return false;
  }

  // Rotate 90d counter-clockwise to match the default display orientation.
  // Mirrors the encoding in saveFramebufferAsBmp() but writes to memory instead of SD.
  int phyWidth = height;
  int phyHeight = width;

  out.clear();
  BmpHeader header;
  createBmpHeader(&header, phyWidth, phyHeight, BmpRowOrder::BottomUp);
  out.insert(out.end(), reinterpret_cast<const uint8_t*>(&header),
             reinterpret_cast<const uint8_t*>(&header) + sizeof(header));

  const uint32_t rowSizePadded = (phyWidth + 31) / 32 * 4;
  // [2026-10-17 e39p1 修复] 与 saveFramebufferAsBmp 同步: 68(X3 528px)→96(覆盖 e39p1 552px → 72B)。
  constexpr size_t kMaxRowSize = 96;
  if (rowSizePadded > kMaxRowSize) {
    return false;
  }

  std::vector<uint8_t> rowBuffer(rowSizePadded, 0);
  for (int outY = 0; outY < phyHeight; outY++) {
    memset(rowBuffer.data(), 0, rowSizePadded);
    for (int outX = 0; outX < phyWidth; outX++) {
      int srcX = width - 1 - outY;      // phyHeight == width
      int srcY = phyWidth - 1 - outX;   // phyWidth == height
      int fbIndex = srcY * (width / 8) + (srcX / 8);
      uint8_t pixel = (framebuffer[fbIndex] >> (7 - (srcX % 8))) & 0x01;
      rowBuffer[outX / 8] |= pixel << (7 - (outX % 8));
    }
    out.insert(out.end(), rowBuffer.begin(), rowBuffer.end());
  }
  return true;
}
