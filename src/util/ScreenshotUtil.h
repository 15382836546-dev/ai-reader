#pragma once
#include <GfxRenderer.h>

#include <cstddef>
#include <string>
#include <vector>

#include "ScreenshotInfo.h"

class ScreenshotUtil {
 public:
  // [2026-10-16] 返回截图落盘的**绝对路径**; 失败(无帧缓冲/写入失败)返回空串。
  //   调用方(阅读器/全局截图键)据此弹 toast 提示目录地址。
  static std::string takeScreenshot(GfxRenderer& renderer);
  static bool saveFramebufferAsBmp(const char* filename, const uint8_t* framebuffer, int width, int height);
  // Encode the framebuffer as a 1-bit BMP (rotated to display orientation) into an
  // in-memory buffer, so it can be streamed over HTTP without writing to SD.
  static bool encodeBmpToMemory(const uint8_t* framebuffer, int width, int height, std::vector<uint8_t>& out);

 private:
  static void buildFilename(const ScreenshotInfo& info, char* buf, size_t bufSize);
};
