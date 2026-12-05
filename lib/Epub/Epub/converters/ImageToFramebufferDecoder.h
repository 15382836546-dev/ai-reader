#pragma once
#include <HalStorage.h>

#include <memory>
#include <string>

class GfxRenderer;

struct ImageDimensions {
  int16_t width;
  int16_t height;
};

struct RenderConfig {
  int x, y;
  int maxWidth, maxHeight;
  bool useGrayscale = true;
  bool useDithering = true;
  bool performanceMode = false;
  bool useExactDimensions = false;  // If true, use maxWidth/maxHeight as exact output size (no recalculation)
  std::string cachePath;            // If non-empty, decoder will write pixel cache to this path
  bool cacheOnly = false;  // [Tier1] If true, decoder fills .pxc but skips all framebuffer writes (off-screen pre-cache)
};

class ImageToFramebufferDecoder {
 public:
  virtual ~ImageToFramebufferDecoder() = default;

  virtual bool decodeToFramebuffer(const std::string& imagePath, GfxRenderer& renderer, const RenderConfig& config) = 0;

  virtual bool getDimensions(const std::string& imagePath, ImageDimensions& dims) const = 0;

  virtual const char* getFormatName() const = 0;

 protected:
  // Size validation helpers.
  // MAX_OUTPUT_PIXELS 约束的是【解码输出】像素数(下采样之后), 而非【原生】像素数。
  // 一张 3.2MP 的 JPEG 若只按 496x682 显示, 解码器在解码期就会下采样到该显示尺寸,
  // 实际产出的输出缓冲仅约 0.34MP(且逐行流式写盘缓存), 设备完全能承载;
  // 因此用输出像素数做守卫, 既能放行"原生超限但显示目标很小"的图, 又能在输出本身
  // 超限时(无约束/放大)继续拒绝真正离谱的大图。输出像素数永远 <= 原生(无约束时相等)。
  static constexpr int MAX_OUTPUT_PIXELS = 3145728;  // 2048 * 1536

  // 【作用】按 RenderConfig 的显示目标(useExactDimensions / maxWidth / maxHeight)
  //   计算解码器实际会产出的输出尺寸, 并校验其像素数不超过 MAX_OUTPUT_PIXELS。
  //   原生超 3MP 但显示目标远小于上限时, 允许解码期下采样到显示尺寸而非拒绝。
  // 【入参】srcWidth/srcHeight: 图片原生尺寸(解码器 getWidth()/getHeight())。
  //   config: 渲染配置; useExactDimensions=true 时输出即 maxWidth×maxHeight,
  //           否则在 maxWidth/maxHeight 约束内等比下采样(scale<=1.0, 永不放大)。
  //   format: 格式名(仅用于日志, 如 "JPEG"/"PNG")。
  // 【返回值】true=输出尺寸安全可解码; false=输出像素数超限或退化(拒绝解码)。
  static bool validateOutputDimensions(int srcWidth, int srcHeight, const RenderConfig& config,
                                       const std::string& format);

  void warnUnsupportedFeature(const std::string& feature, const std::string& imagePath);
};
