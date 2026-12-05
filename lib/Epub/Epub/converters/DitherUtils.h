#pragma once

#include <stdint.h>

#include <array>
#include <cmath>

// 本文件提供的符号:
//   bayer4x4[4][4]        —— 4x4 Bayer 有序抖动阈值矩阵(0..15)
//   photoToneLut()        —— 照片色调映射 LUT(256B 静态表, 首次调用构建一次)
//   applyPhotoTone(gray)  —— 单像素色调映射(查表)
//   applyBayerDither4Level(gray, x, y) —— 色调映射 + Bayer 抖动 + 量化到 4 级(0..3)
//
// [2026-09-30] EPUB 内嵌图"又暗又糊"修复: 原管线把解码灰度直接喂 4 级量化
//   (阈值 64/128/192), 而真实照片/扫图的中位亮度通常在 150~190 —— 全部落进
//   level 2(暗档), 分带灰度合成后整页发暗(离线复现: 全图 BW 平面落墨 52%,
//   中间调区 84% 落墨)。现对齐 ImageViewer 的 CoverImage::getPhotoToneLut()(v4):
//   黑点裁剪 + 白点裁剪 + 中间拉伸 + gamma 0.80 提亮, 再进抖动量化。
//   离线复现实测: 全图落墨 52% -> 27.6%, 中间调区 84% -> 33%。

// 4x4 Bayer matrix for ordered dithering
inline const uint8_t bayer4x4[4][4] = {
    {0, 8, 2, 10},
    {12, 4, 14, 6},
    {3, 11, 1, 9},
    {15, 7, 13, 5},
};

// 作用: 返回照片色调映射 LUT(256 字节静态表, 首次使用构建一次, 运行时零浮点)。
//   参数与 src/util/CoverImage.cpp 的 getPhotoToneLut()(v4, 2026-09-21 实机标定)保持一致:
//     in <= kBlackPoint(40)  -> 0   纯黑(阴影零网点)
//     in >= kWhitePoint(200) -> 255 纯白(天空/高光/纸面零网点)
//     中间线性拉伸 + gamma 0.80(gamma<1 提亮中间调, 落墨密度下降)
//   注意: lib/Epub 无法依赖 src/util 的 CoverImage(库依赖方向), 故此处自持一份同参数实现;
//   若实机观感需微调, 两处参数应同步改。
// 入参: 无。
// 返回值: 256 字节 LUT 表指针(进程生命周期内有效)。
inline const uint8_t* photoToneLut() {
  static const std::array<uint8_t, 256> lut = []() {
    std::array<uint8_t, 256> t{};
    constexpr int kBlackPoint = 40;   // <=此值裁为纯黑(阴影零网点)
    constexpr int kWhitePoint = 200;  // >=此值裁为纯白(高光/纸面零网点)
    constexpr double kGamma = 0.80;   // gamma<1 提亮中间调; 1.0=纯线性
    const double kRange = static_cast<double>(kWhitePoint - kBlackPoint);
    for (int i = 0; i < 256; ++i) {
      if (i <= kBlackPoint) { t[i] = 0; continue; }
      if (i >= kWhitePoint) { t[i] = 255; continue; }
      const double v = (i - kBlackPoint) / kRange;
      int o = static_cast<int>(std::round(255.0 * std::pow(v, kGamma)));
      if (o < 0) o = 0; else if (o > 255) o = 255;
      t[i] = static_cast<uint8_t>(o);
    }
    return t;
  }();
  return lut.data();
}

// 作用: 单像素照片色调映射(查表), 见 photoToneLut() 说明。
// 入参: gray —— 解码出的 8bit 灰度(0..255)。
// 返回值: 映射后的 8bit 灰度(0..255)。
inline uint8_t applyPhotoTone(uint8_t gray) { return photoToneLut()[gray]; }

// Apply Bayer dithering and quantize to 4 levels (0-3)
// Stateless - works correctly with any pixel processing order
// [2026-09-30] 量化前先过照片色调 LUT 提亮(原因见文件头注释)。
inline uint8_t applyBayerDither4Level(uint8_t gray, int x, int y) {
  gray = applyPhotoTone(gray);
  int bayer = bayer4x4[y & 3][x & 3];
  int dither = (bayer - 8) * 5;  // Scale to +/-40 (half of quantization step 85)

  int adjusted = gray + dither;
  if (adjusted < 0) adjusted = 0;
  if (adjusted > 255) adjusted = 255;

  if (adjusted < 64) return 0;
  if (adjusted < 128) return 1;
  if (adjusted < 192) return 2;
  return 3;
}

// 作用: 纯黑白(1bpp)面板专用的 Bayer 直接二值化抖动。
//   【为什么需要】4 级量化(0..3)在 1bpp 面板上被 DirectPixelWriter::writePixel 的 BW 分支
//   (pixelValue < 3 画黑)折叠成"非最亮档全黑"——中间调(level 1/2)整片变黑, 照片"好黑看不清"。
//   本函数在色调 LUT 之后用均匀铺满 [0,255) 的 16 级 Bayer 阈值直接二值化,
//   落墨密度 ≈ 1 - 亮度/255, 中间调恢复为疏密可控的黑白点阵(与亮度成正比)。
// 入参: gray —— 解码出的 8bit 灰度; x/y —— 屏幕坐标(取 Bayer 阈值, 须逐像素递增)。
// 返回值: 复用 4 级语义 —— 0=黑(writePixel 画), 3=白(writePixel 不画)。
inline uint8_t applyBayerDither1Bit(uint8_t gray, int x, int y) {
  gray = applyPhotoTone(gray);
  const int threshold = bayer4x4[y & 3][x & 3] * 16 + 8;  // 8,24,40,...,248 均匀阈值
  return (gray >= threshold) ? 3 : 0;
}

// 作用: 统一的"8bit 灰度 -> 最终像素值"映射入口, 按面板能力分流。
//   bw1bit=true(纯黑白面板, enable4Gray=false): 1bit 直接抖动/二值化;
//   bw1bit=false(4 灰阶面板): 原有 4 级量化管线不变。
// 入参: gray —— 8bit 灰度; x/y —— 屏幕坐标(抖动用); bw1bit —— 是否 1bpp 面板;
//       useDithering —— 渲染配置的抖动开关。
// 返回值: 0..3(0=黑, 3=白; 1/2 仅 4 灰阶面板会产生)。
inline uint8_t mapGrayToPixel(uint8_t gray, int x, int y, bool bw1bit, bool useDithering) {
  if (bw1bit) {
    if (useDithering) return applyBayerDither1Bit(gray, x, y);
    return (applyPhotoTone(gray) >= 128) ? 3 : 0;  // 关抖动: 中点阈值二值化
  }
  if (useDithering) return applyBayerDither4Level(gray, x, y);
  uint8_t v = applyPhotoTone(gray) / 85;
  if (v > 3) v = 3;
  return v;
}
