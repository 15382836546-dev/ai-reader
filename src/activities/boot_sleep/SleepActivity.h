#pragma once
#include "activities/Activity.h"

#include <string>

class Bitmap;

class SleepActivity final : public Activity {
 public:
  explicit SleepActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, bool fromTimeout = false,
                         bool forPowerOff = false)
      : Activity("Sleep", renderer, mappedInput), fromTimeout(fromTimeout), forPowerOff(forPowerOff) {}
  void onEnter() override;
  void render(RenderLock&&) override;  // 截图支持: CMD:SCREENSHOT 的 requestUpdateAndWait() 经此重绘休眠/关机画面进帧缓冲

 private:
  void drawSleepScreen();  // 休眠/关机画面绘制(清屏+上屏), onEnter 与 render 共用, 行为与原 onEnter 一次性绘制一致
  void renderDefaultSleepScreen() const;
  void renderCustomSleepScreen() const;
  void renderCoverSleepScreen() const;
  void renderBitmapSleepScreen(const Bitmap& bitmap) const;
  void renderLastScreenSleepScreen() const;
  void renderBlankSleepScreen() const;

  // ---- Power-off 专属渲染(关机画面, 读 NVS/SETTINGS.powerOffScreen) ----
  // 【作用】按 SETTINGS.powerOffScreen 渲染关机画面：
  //        Default        = [2026-08-29 修订] 显示内置默认封面位图(552x768 1bpp,
  //                         src/images/DefaultPowerOffCover.h), 不再是整屏涂黑;
  //        AI-Reader Logo = 显示内置 logo120(src/images/Logo120.png 预格式化位图)；
  //        Custom         = 优先显示用户在文件浏览器里指定的那张图(路径存 NVS)，
  //                         无记录则显示 /Cloud/Image/ 下首张图片(png/jpg/jpeg；壁纸/封面/屏保混放，取字典序首张)，都没有则黑屏。
  //        所有图片一律按【图片默认方向】显示，全链路不做旋转(rotate90CCW=false)。
  void renderPowerOffScreen() const;
  void renderAiLogoPowerOff() const;  // 关机画面=AI-Reader Logo(内置 logo120, 不旋转)
  // 【作用】Custom 模式下渲染用户在文件浏览器里指定的关机壁纸(路径存 NVS poffwp 键):
  //        .bmp 走 Bitmap 解析, .png/.jpg 走 renderImageFileSleepScreenWithFallback
  //        (CoverImage 直写优先, PNG 堆不足时自动降级到低堆转换兜底)。
  // 【返回值】bool — true=已成功显示壁纸; false=无记录/文件失效/解码失败(调用方回退到目录扫描或黑屏)。
  bool renderPowerOffWallpaper() const;
  // 关机画面=显示内置默认封面位图(1bpp): 3.98" 屏用 DefaultPowerOffCover.h(552x768, 源 3.98.png),
  //   4.2" 屏(e39p1_42)用 DefaultPowerOffCover42.h(480x800, 源 4.5.png); 编译期按设备宏二选一。
  void renderDefaultPowerOff() const;

  // 【作用】图片休眠屏: 取自 CMD:IMG 的"加载图片并展示"逻辑(不含任何下载), 把 path 指向的
  //         图片(任意格式, 按 magic 嗅探)解码成 1bpp 并居中直写帧缓冲。解码成功返回 true(已上屏),
  //         文件不存在/解码失败返回 false(调用方回退到其它休眠屏)。
  // 【入参】path — SD 卡图片绝对路径(如 "/cloud/image/17847921688467.png", 实为 JPEG 内容)。
  // 【返回值】bool — true=已成功显示图片; false=未显示(需回退)。
  bool renderImageFileSleepScreen(const std::string& path) const;

  // 【作用】PNG/JPEG 关机壁纸统一渲染入口(两级降级):
  //         ① CoverImage 直写路径(快, 解码即绘; JPEG 解码器 ~17.5KB 在碎片化堆里通常放得下);
  //         ② PNG 专用低堆兜底(见 renderPngFileSleepScreenLowHeap): PNGdec 解码器对象 ~47KB
  //            是硬墙, 关机时刻堆碎片化(实测 largest=31732 < 47KB+2KB 边际)时 ①必然 skip。
  // 【入参】path — 图片绝对路径(png/jpg/jpeg; PNG 判定用扩展名, 内容嗅探已由 ① 完成)。
  // 【返回值】bool — true=已上屏; false=两级都失败(调用方回退默认封面)。
  bool renderImageFileSleepScreenWithFallback(const std::string& path) const;

  // 【作用】PNG 壁纸低堆兜底: 不用 PNGdec(~47KB 硬墙), 改走 PngToBmpConverter 流式转换管线
  //         (与 SleepImagePickerActivity::setWallpaper 生成 sleep_wallpaper.bmp 同源):
  //         先 FrameBufferLoan 把帧缓冲借给 buildscratch, InflateStream 从借用区零堆拿
  //         inflate 状态(~11KB)+32KB 滑窗(行缓冲合计 ~10KB, 31KB 最大块容纳有余),
  //         PNG -> 2-bit BMP(全屏 crop)落盘临时文件, 再 Bitmap+renderBitmapSleepScreen 上屏。
  // 【入参】path — 源 PNG 绝对路径。
  // 【返回值】bool — true=已上屏; false=转换/解析/渲染失败(调用方回退默认封面)。
  bool renderPngFileSleepScreenLowHeap(const std::string& path) const;

  // 【作用】开机壁纸 1-bit 缓存【读取侧】: 缓存 BMP 与其"源路径标识"文件都在、且标识内容等于
  //         当前源路径时, 直接把缓存 BMP 交给 renderBitmapSleepScreen 上屏, 跳过十几秒的
  //         PNG 流式转换(转换只在首次/换图时做一次, 之后每次关机都是秒开)。
  // 【入参】path — 源 PNG 绝对路径(与缓存标识逐字节比对)。
  // 【返回值】bool — true=缓存命中且已上屏; false=未命中或渲染失败(调用方需现场转换)。
  bool renderCached1BitWallpaper(const std::string& path) const;

  // 【作用】开机壁纸 1-bit 缓存【写入侧】: 把源 PNG 经 PngToBmpConverter 流式转成 1-bit BMP
  //         (单级 Floyd–Steinberg 误差扩散, 不经 2-bit 中间态二次量化)落盘为缓存文件,
  //         同时把源路径写进标识文件, 然后上屏。
  //         转换期间走 FrameBufferLoan 借用帧缓冲作 inflate scratch, 全程喂狗。
  // 【入参】path — 源 PNG 绝对路径。
  // 【返回值】bool — true=转换并上屏成功; false=任一步失败(调用方回退 2-bit 管线)。
  bool buildAndRender1BitWallpaper(const std::string& path) const;

  bool fromTimeout = false;
  bool forPowerOff = false;  // true=本次进入是「关机」(非休眠), 走关机画面逻辑
};
