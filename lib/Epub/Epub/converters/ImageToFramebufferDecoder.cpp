#include "ImageToFramebufferDecoder.h"

#include <Logging.h>

bool ImageToFramebufferDecoder::validateOutputDimensions(int srcWidth, int srcHeight, const RenderConfig& config,
                                                        const std::string& format) {
  // 计算解码器实际会产出的【输出】尺寸:
  //  - useExactDimensions=true 时, 输出即 RenderConfig 给定的 maxWidth×maxHeight(布局显示目标);
  //  - 否则在 maxWidth/maxHeight 约束内等比下采样, 且永不放大(scale<=1.0)。
  // 输出像素数永远 <= 原生像素数(无约束时输出==原生), 故校验输出比校验原生更安全:
  // 既不会放过真正离谱的大图(输出仍超限会被拦), 又能放行"原生超限但显示目标很小"的图。
  int outW, outH;
  if (config.useExactDimensions && config.maxWidth > 0 && config.maxHeight > 0) {
    outW = config.maxWidth;
    outH = config.maxHeight;
  } else {
    float scale = 1.0f;
    if (config.maxWidth > 0 && srcWidth > config.maxWidth) {
      const float s = static_cast<float>(config.maxWidth) / srcWidth;
      if (s < scale) scale = s;
    }
    if (config.maxHeight > 0 && srcHeight > config.maxHeight) {
      const float s = static_cast<float>(config.maxHeight) / srcHeight;
      if (s < scale) scale = s;
    }
    if (scale > 1.0f) scale = 1.0f;  // 永不放大
    outW = static_cast<int>(srcWidth * scale);
    outH = static_cast<int>(srcHeight * scale);
  }

  if (outW <= 0 || outH <= 0) {
    LOG_ERR("IMG", "Image has degenerate output dimensions (%dx%d) %s, skipping render", outW, outH, format.c_str());
    return false;
  }
  if (outW * outH > MAX_OUTPUT_PIXELS) {
    LOG_ERR("IMG", "Image output too large (out %dx%d = %d pixels %s from source %dx%d), max supported: %d pixels",
            outW, outH, outW * outH, format.c_str(), srcWidth, srcHeight, MAX_OUTPUT_PIXELS);
    return false;
  }
  return true;
}

void ImageToFramebufferDecoder::warnUnsupportedFeature(const std::string& feature, const std::string& imagePath) {
  LOG_ERR("IMG", "Warning: Unsupported feature '%s' in image '%s'. Image may not display correctly.", feature.c_str(),
          imagePath.c_str());
}
