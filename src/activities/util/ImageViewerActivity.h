#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include <HalDisplay.h>  // HalDisplay::RefreshMode —— frameRefreshMode() 返回类型(FAST/HALF)

#include "activities/Activity.h"
#include "components/OptionPopup.h"

// 图片查看器: 打开 PNG / JPEG / BMP 本地与云图片。
//   【解码方式 · 参照 SleepActivity 的 custom 绘制路径(2026-08-31 修正)】
//   早期实现把解码放进独立 pthread worker(16KB 栈), 该栈从 DRAM 切走 16KB 连续块,
//   使 CoverImage::decodeTo1bppFromFile 的堆上限检查(largest < 解码器~48KB+margin)失败 ->
//   "[Cover] skip decode (heap too low)" -> 图片不显示, 设备随后休眠露出 SleepActivity,
//   被误判为"跳转到了 SleepActivity"。
//   现改为与 SleepActivity::renderImageFileSleepScreen / renderBitmapSleepScreen 完全一致的做法:
//   在 Activity 自身调用链上【内联同步解码】, 不另起 worker、不占 16KB 栈; 解码回调里每 1024 像素
//   resetTaskWatchdogIfSubscribed() 喂狗(与 Sleep 同款), 故 heap 余量足够解全屏 PNG/JPEG。
//     - PNG/JPEG -> CoverImage::decodeTo1bppFromFile(直写帧缓冲, 居中) —— 与 renderImageFileSleepScreen 同款;
//     - BMP      -> Bitmap 解析 + renderer.drawBitmap(bitmap,x,y,pageW,pageH,cropX,cropY) 缩放/裁剪 —— 与 renderBitmapSleepScreen 同款。
//   全程停留在 ImageViewerActivity, 绝不跳转/重启 SleepActivity。
//   【交互】Confirm 弹 OptionPopup(问句标题 STR_SET_POWER_OFF_WALLPAPER_PROMPT + 确认/取消) 写入
//   NVS(poffwp); Back 退出。文案走 i18n(STR_SET_POWER_OFF_WALLPAPER_PROMPT / STR_CONFIRM / STR_CANCEL), 各语言官方文案。
class ImageViewerActivity : public Activity {
 public:
  ImageViewerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string path);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&& lock) override;

 private:
  // 【作用】内联同步解码 filePath 指向的图片(不另起线程), 直接绘到帧缓冲并推屏。
  //   根据扩展名分流: BMP -> Bitmap+drawBitmap; 其余(PNG/JPEG)-> CoverImage 直写 + 同步缓存 1bpp。
  //   解码回调每 1024 像素喂一次 TWDT(与 SleepActivity::renderImageFileSleepScreen 同款), 防止长解码饿死看门狗。
  //   解码成功置 decodeOk_=true; 失败(堆不足/非图片/损坏)置 decodeOk_=false 由 render 显示英文提示。
  void decodeInline();

  // 【作用】仅解码并把图像写到 framebuffer, 不清屏不推屏不画 "Decoding..." 占位。
  //   - 由 decodeInline() 调用(在占位 + displayBuffer 之后); 也由 popup 激活分支调用(无占位, 直接覆盖 framebuffer)。
  //   - PNG/JPEG 走 CoverImage 直写 + 同步写 imageBitmap_(1bpp packed, 用于 popup 期间重画底图)。
  //     BMP 不缓存(用 Bitmap::drawBitmap), 弹 popup 时会重新解析 BMP 文件(慢但少见)。
  void decodeAndPlot();

  // 【作用】decodeAndPlot() 之后、displayBuffer() 之前调用: 优先重建被解码期释放的 _prevFb 差分基准。
  //   [2026-10-23 反转优先级] 52KB 图片缓存 imageBitmapBuf_ 与 _prevFb 在无 PSRAM 板上无法同时
  //   驻留(各 52KB 争同一块连续 DRAM) —— 优先保留缓存(重解码 ≈4s 远贵于一次全刷), _prevFb
  //   重建失败时接受降级。[2026-11-12 用户指令] 降级时不硬吃"每帧 GC 全清": 改启用黑基差分
  //   (setBlackBaseMode(true), 黑台账=控制器 old RAM, 不依赖 _prevFb) —— 建立帧一次 GC 后,
  //   后续弹窗/重绘帧走黑台账差分 ~400ms, 消除"弹窗内每按一次键就整屏闪一次"。常态(ensure
  //   成功)不变: 本页保持黑基豁免, 走 _prevFb 差分。返回 void, 仅打点。
  void ensurePrevFbAfterDecode();

  // 【作用】把 imageBitmap_ 缓存的 1bpp 像素写回 framebuffer, 居中位置 = (imageOffsetX_, imageOffsetY_)。
  //   用于弹 popup 时主动重画底图, 不依赖 framebuffer 残留像素(因 OptionPopup::processRender
  //   默认 FULL_REFRESH 会触发 e-ink GC 波形, 抹掉之前的 image 像素)。
  //   缓存缺失则空操作(弹 popup 期间应已触发 decodeAndPlot 重建缓存)。
  void drawCachedImageToFramebuffer() const;

  // 【作用】弹出"设为关机壁纸"OptionPopup(2 选项)。选中 0 -> NvsStore::instance().setPowerOffWallpaperPath() 写 NVS;
  //   选中 1 -> 仅关闭。关闭后重解码(直写无中间缓冲, 弹窗覆盖处需重解恢复)。
  void showWallpaperPopup();

  // 【作用】解码失败时, 把 CoverImage 透出的最近一次错误码(PNGdec / JPEGDEC 内部 err)翻译成
  //   【用户可读的英文短句】, 写入 failMsg_ 供 render 显示。
  //   [2026-09-07] 原先失败一律显示 "Unsupported or corrupt image", 无法区分【堆不足】与
  //   【文件损坏 / 格式不支持】—— 两者处置完全不同(前者可走低堆降级, 后者只能换图),
  //   故改为按错误码给出具体原因。
  // 【入参】无(读 CoverImage::getLastPngError() / getLastJpegError() 的进程级最近值, 并按
  //         filePath 扩展名决定读哪一个)。
  // 【返回值】无; 结果写入 failMsg_。
  void buildFailureMessage();

  // 【作用】本页推屏模式选择器(所有 displayBuffer 调用统一走这里)。
  //   [2026-11-12 二次修正] 用户 log 实证: setBlackBaseMode(true) 后弹窗帧仍 GC(full-clear)。
  //   根因在 UC8279 驱动(Uc8279Driver.cpp:774): useGc = (mode==Full || mode==Half),
  //   即【HALF_REFRESH 在 UC8279 上就是 GC 全清】, 而 FreeInkDisplay 黑基分支把调用方
  //   传入的 mode 原样透传给驱动 → 常规帧传 HALF 就永远吃不到 LUT_DU_BLACKBASE 差分。
  //   修复: 黑基兜底会话(blackBaseFallback_)下改推 FAST_REFRESH —— 驱动侧
  //   _skipOldRamWrite 常规帧走 LUT_DU_BLACKBASE 黑台账差分(~400ms 无全清);
  //   建立帧(哈希未命中)仍是一次 GC, 代价与降级全刷相同, 属不可避免的一次性成本。
  // 【入参】无。
  // 【返回值】HalDisplay::RefreshMode — FAST_REFRESH(黑基兜底会话) / HALF_REFRESH(常态)。
  //   非 FLASH_SOFT_DU 构建恒返回 HALF_REFRESH(无黑基机制, 行为与旧版一致)。
  HalDisplay::RefreshMode frameRefreshMode() const;

  // 【作用】PNG/JPEG 低堆降级解码: 当 CoverImage(PNGdec) 因【堆不足】失败时, 改走
  //   PngToBmpConverter 流式转换管线(自实现 inflate, 不依赖 PNGdec 的 ~47KB 解码器对象),
  //   把源 PNG 转成 1-bit BMP 落临时文件, 再用 Bitmap + drawBitmap 居中的方式上屏。
  //   —— 与 SleepActivity::buildAndRender1BitWallpaper 同款思路(关机壁纸的低堆兜底)。
  // 【入参】无(用成员 filePath / screenW_ / screenH_)。
  // 【返回值】bool — true=降级解码并已上屏(调用方置 decodeOk_=true); false=降级也失败。
  // 【注意】仅对 PNG 有意义(转换器只吃 PNG); JPEG 堆不足时不走本路径。
  bool decodePngLowHeapFallback();

  std::string filePath;
  OptionPopup wallpaperPopup_;
  // 解码失败的具体原因(根因已透传, 非笼统文案), render 直接取用。
  //   初值即"兜底文案": 若失败路径因故未走到 buildFailureMessage()(如未来新增的失败分支),
  //   仍显示有意义的英文提示而不是空串。
  char failMsg_[64] = "Unsupported or corrupt image";
  bool needsDecode_ = true;      // render 检测到需解码(首帧 / 弹窗关闭后)才重解, 平时只叠加提示
  bool decodeOk_ = false;        // 上次解码是否成功
  bool sizeTooLarge_ = false;    // [2026-10-19] 文件 >3MB 预检命中: 失败屏显改用"图片太大"专属文案
  bool popupWasActive_ = false;  // 上一帧弹窗是否激活(检测关闭以触发重解码)
  int screenW_ = 0, screenH_ = 0;

  // === 1bpp 图像缓存（用于弹 popup 期间主动重画底图） ===
  // 【2026-08-31 新增】弹 popup 时的根因：OptionPopup::processRender() 内部调 displayBuffer()
  //   不带参数 → 默认 FULL_REFRESH → e-ink GC 强波形 → 抹掉之前的 image 像素。
  //   修复: 弹 popup 时主动重画 image (走 HALF_REFRESH 推屏, image 不会被 GC 擦掉)。
  //   直写帧缓冲原本没有中间 bitmap, 故补一个 1bpp packed 缓存(最多 screenW*screenH/8 = 52992B)。
  //   用 new(std::nothrow) 分配, 失败时为 nullptr (DRAM 紧张时降级: 弹 popup 期间重新解码, 慢但正确)。
  std::unique_ptr<uint8_t[]> imageBitmapBuf_;  // 1bpp, bit=1=白/0=黑（与 CoverImage::produceOutput 一致）
  size_t imageBitmapBufSize_ = 0;               // 实际分配字节数 (= screenW_ * screenH_ / 8)
  int imageOutW_ = 0;                           // 解码输出宽（像素）
  int imageOutH_ = 0;                           // 解码输出高（像素）
  int imageOffsetX_ = 0;                        // 居中偏移 x
  int imageOffsetY_ = 0;                        // 居中偏移 y

  // [2026-09-08] 解码期 _prevFb(差分基准帧, ~52KB DRAM)释放追踪: 进入解码前释放给解码器/缓存腾连续内存,
  //   避免无 PSRAM 板(largest 不够)解码失败白屏; onExit 统一 ensurePrevFrameBuffer + forceFullClearNext 恢复。
  //   参考 CloudBookDownloadActivity 的释放范式: 释放后若有刷新, displayBuffer() 入口会自动重建 _prevFb(全白)。
  bool prevFbReleased_    = false;  // _prevFb 是否已释放
  bool prevFbReallocated_ = false;  // 渲染曾把 _prevFb 重建回来(内容=全白), onExit 需 ensure+全清恢复

  // [2026-11-12] 黑基兜底会话标志: ensurePrevFbAfterDecode() 中 ensure 失败时与
  //   display.setBlackBaseMode(true) 一同置位。置位后本页所有推屏走 frameRefreshMode()
  //   → FAST_REFRESH(黑台账差分), 否则 HALF 会被 UC8279 当 GC 全清(见 frameRefreshMode 注释)。
  bool blackBaseFallback_ = false;
};
