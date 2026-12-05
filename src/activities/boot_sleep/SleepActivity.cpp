#include "SleepActivity.h"

#include <Arduino.h>  // millis(): 1-bit 壁纸转换分相耗时打点(见 buildAndRender1BitWallpaper)

#include <algorithm>  // std::min: drawCoverFullScreen 里把位图尺寸裁剪到屏幕边界
#include <Bitmap.h>  // Bitmap/BmpReaderError: 低堆兜底路径解析转换产物 BMP(PngToBmpConverter 输出)
#include <Epub.h>
#include <FsHelpers.h>
#include <Mobi.h>  // Mobi::tempEpubPathFor: 由 .mobi 路径推导重组临时 EPUB, 复用 Epub 封面
#include <GfxRenderer.h>
#include <HalDisplay.h>  // 全局 display 对象: releasePrevFrameBuffer()/ensurePrevFrameBuffer()/forceFullClearNext()
#include <HalGPIO.h>
#include <esp_heap_caps.h>  // heap_caps_get_free_size()/get_largest_free_block(): 释放 _prevFb 前后的堆快照诊断
#include <HalStorage.h>
#include <I18n.h>
#include <Pdf.h>  // Pdf: PDF 书籍的关机封面(用已渲染过的第 0 页)
#include <PngToBmpConverter.h>  // PngToBmpConverter::pngFileToBmpStream: PNG 低堆兜底转换(自实现 inflate, 非 PNGdec)
#include <Txt.h>
#include <Xtc.h>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "NvsStore.h"  // NvsStore::getPowerOffWallpaperPath(): Custom 模式读用户指定的壁纸路径
#include "activities/reader/ReaderUtils.h"
#include "components/UITheme.h"
#include "fontIds.h"
// [2026-10-23 分板型默认封面] e39p1/e39p1_cn(3.98" 768x552, Portrait 逻辑视口 552x768)用
//   DefaultPowerOffCover(源 3.98.png, 552x768 满屏); e39p1_42(4.2" SE0450NQW03 800x480,
//   Portrait 逻辑视口 480x800)用 DefaultPowerOffCover42(源 4.5.png, 480x800 满屏) ——
//   若 42 屏继续用 552 宽位图, drawCoverFullScreen 会裁掉右侧 72 列, 故按设备宏二选一编入。
//   两头文件数组各只有一份被编入(编译期 #if 选择), static const 进 flash(.rodata)不占 DRAM 堆。
#if FREEINK_DEVICE_E39P1_42
#include "images/DefaultPowerOffCover42.h"  // 1bpp 480x800 默认封面位图(4.2" 屏 POWER_OFF_DEFAULT 关机画面)
#else
#include "images/DefaultPowerOffCover.h"  // 1bpp 552x768 默认封面位图(POWER_OFF_DEFAULT 关机画面)
#endif
#ifdef E39P1_JLX
#include "images/DefaultSleepCoverJLX.h"  // [E39P1_JLX] 1bpp 552x768 默认休眠图片(QR 说明图; 仅 env:e39p1_jlx 编入, 53KB rodata)
#endif
#ifdef E39P1_PREVIEW_HOME
// [2026-11-20 e39p1_preview] 预览固件(env:e39p1_preview)专属默认关机封面(源 "3.98 inch.png",
//   552x768 1bpp, "读"字海报图)。仅预览固件编入(53KB rodata), 正式 env 不受影响。
#include "images/DefaultPowerOffCoverPreview.h"
#endif
#include "images/Logo120.h"
#include "images/MoonIcon.h"
#include "util/CoverImage.h"   // CoverImage::decodeTo1bppFromFile(直写帧缓冲模式)
#include "util/TaskWatchdog.h"  // resetTaskWatchdogIfSubscribed(): 阻塞解码期间喂 TWDT, 防看门狗重启

namespace {
// 关机画面 Custom 选项的图片来源目录: 与 CloudBookDownloadActivity 的 kImageDir 保持一致
//   (手机推送 type=1/2/3 图片统一落盘于此, 文件名保留云端 name, 形如 <name>.png / <name>.jpg;
//   此处取目录内字典序首张图作为关机壁纸——注意壁纸/封面/屏保混放, 首张可能非壁纸)。
constexpr const char* kPowerOffWallpaperDir = "/Cloud/Image";

// [2026-09-04] 关机/休眠壁纸的【1-bit 缓存】文件(及它的"源路径标识"文件)。
//   为什么需要缓存: PNG 低堆流式转换(自实现 inflate + 单级 FS 误差扩散)处理一张 1536x1024 的图
//   实测要十几秒 —— 每次关机都重算一次是不可接受的。而壁纸一旦选定就很少变, 故把转换产物
//   (已是最终 1bpp, 直接铺帧缓冲即可)落盘, 之后每次关机只做"读 BMP + 上屏", 秒开。
//   缓存文件: 1-bit BMP, 内容是最终显示位图。
//   标识文件: 纯文本, 内容是转换时的【源 PNG 绝对路径】。下次开机读它来判定缓存是否仍然对应
//             当前壁纸 —— 用户换图后路径变了 -> 标识不匹配 -> 重新转换并覆盖缓存。
//   两者放在 /.aireader/ 持久化根目录(recent.json 同级), 该目录必然存在。
// [2026-09-04 v2] 文件名带版本号: gamma 0.65 提亮上线后产物变了, 换名即作废旧缓存
//   (旧 _1b.bmp 与新名不匹配 -> 必然重转), 防止命中"无提亮的旧图"。
// [2026-09-04 v3] 转换器真裁切上线(1152x768 -> 552x768), 再作废一次: v2 缓存是
//   "整幅 fit 缩小 + 上下白边"的失真图, 必须重转。
constexpr const char* kWallpaper1BitCacheBmp = "/.aireader/poweroff_wallpaper_v3.bmp";
constexpr const char* kWallpaper1BitCacheTag = "/.aireader/poweroff_wallpaper_v3.src";

// 【作用】在目录 dir 下找出【首张】可解码图片(png / jpg / jpeg)的绝对路径。
//         "首张"取【文件名字典序最小】的一张——FATFS 的目录枚举顺序不保证稳定, 若直接用
//         openNextFile 的第一个结果, 同一张卡不同次开机可能给出不同图; 取字典序最小可保证
//         每次关机都显示同一张。
//         只收 png/jpg/jpeg: 下游 CoverImage::decodeTo1bppFromFile 按 magic 只识别 PNG/JPEG,
//         BMP 不在其能力内(BMP 走的是另一条 Bitmap+drawBitmap 路径, 关机画面不使用)。
// 【入参】dir — SD 卡上的目录绝对路径(如 "/Cloud/Image")。
// 【返回值】std::string — 找到返回 "<dir>/<filename>"; 目录不存在 / 不是目录 / 无图片时返回空串。
std::string findFirstImageInDir(const char* dir) {
  // 作用: Storage.open(path) -> HalFile, 以只读方式打开路径(目录也用同一接口); 失败返回"假"对象。
  auto d = Storage.open(dir);
  if (!d) return {};
  if (!d.isDirectory()) {
    d.close();
    return {};
  }
  std::string best;   // 当前字典序最小的候选文件名(不含目录前缀)
  char name[256];
  // 作用: d.openNextFile() 逐个取出目录下的下一个条目; 返回"假"对象表示枚举结束。
  for (auto f = d.openNextFile(); f; f = d.openNextFile()) {
    if (f.isDirectory()) {
      f.close();
      continue;
    }
    // 作用: f.getName(buf, size) 把条目文件名(不含路径)写入 buf。
    f.getName(name, sizeof(name));
    f.close();
    const std::string filename(name);
    if (filename.empty() || filename[0] == '.') continue;  // 跳过隐藏文件 / FATFS 元数据
    if (!FsHelpers::hasPngExtension(filename) && !FsHelpers::hasJpgExtension(filename)) continue;
    if (best.empty() || filename < best) best = filename;
  }
  d.close();
  if (best.empty()) return {};
  return std::string(dir) + "/" + best;
}

// 【作用】把 srcSize×srcSize 的 1bpp MSB-first 方形位图(bit0=有墨)按最近邻缩放绘制到屏上
//       dstSize×dstSize 区域, 应用于 Logo120 这种预旋转位图。与 BootActivity::drawLogoScaled 完全一致
//       (同款 90° CCW 预编码方阵、同款实心最近邻上采样), 使关机画面与开机 Logo 视觉一致。
//       【方向映射】与 GfxRenderer::drawIcon / drawIconScaled 完全一致: 源(row,col) -> 屏(srcSize-1-row, col)。
//       【实心填充】遍历【目标】每个像素、反查其对应源像素, 放大(192>120)时不会像"按源像素逐点画 1 点"
//         那样漏像素导致发灰; 每个目标像素都被正确落墨, logo 实心填充、黑色饱和。
// 【入参】renderer=绘制目标; bitmap=源位图; x/y=缩放后图标左上角屏幕坐标;
//        srcSize=源位图边长(如 120); dstSize=屏上目标边长(如 192)。
// 【返回值】无。
void drawLogoScaled(const GfxRenderer& renderer, const uint8_t bitmap[], const int x, const int y,
                    const int srcSize, const int dstSize) {
  if (bitmap == nullptr || srcSize <= 0 || dstSize <= 0) return;
  const int srcRowBytes = (srcSize + 7) / 8;
  // 遍历【目标】每个像素(保证放大实心), 反查源像素:
  //   dstX -> 源 row = (srcSize-1) - dstX*srcSize/dstSize  (与正向 (srcSize-1-row) 反函数一致)
  //   dstY -> 源 col = dstY*srcSize/dstSize                (与正向 col 反函数一致)
  for (int dstY = 0; dstY < dstSize; ++dstY) {
    const int col = dstY * srcSize / dstSize;
    for (int dstX = 0; dstX < dstSize; ++dstX) {
      const int row = srcSize - 1 - dstX * srcSize / dstSize;
      const uint8_t byte = bitmap[row * srcRowBytes + (col >> 3)];
      const bool ink = ((byte >> (7 - (col & 7))) & 1) == 0;  // 位 0 = 有墨
      if (!ink) continue;
      renderer.drawPixel(x + dstX, y + dstY, true);
    }
  }
}
// 关机画面 Logo 放大到 192(与 BootActivity 开机 Logo 同尺寸, 居中后上下留白均匀)。
constexpr int kBootLogoSize = 152;
}  // namespace

void SleepActivity::onEnter() {
  Activity::onEnter();
  drawSleepScreen();   // 休眠/关机画面绘制并上屏(行为与原 onEnter 一次性绘制一致)
}

void SleepActivity::drawSleepScreen() {
  // 关机路径：不走休眠逻辑(quick-resume/图片休眠屏/按 sleepScreen 分支), 直接按 powerOffScreen 渲染。
  if (forPowerOff) {
    renderPowerOffScreen();
    return;
  }

  const bool renderQuickResume =
      SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
      (fromTimeout &&
       SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT);

  if (renderQuickResume) {
    return renderLastScreenSleepScreen();
  }

  // Show popup with reader orientation only when going to sleep from reader
  if (APP_STATE.lastSleepFromReader) {
    ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
    GUI.drawPopup(renderer, tr(STR_ENTERING_SLEEP));
    renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  } else {
    GUI.drawPopup(renderer, tr(STR_ENTERING_SLEEP));
  }

  switch (SETTINGS.sleepScreen) {
    case (CrossPointSettings::SLEEP_SCREEN_MODE::BLANK):
      return renderBlankSleepScreen();
    case (CrossPointSettings::SLEEP_SCREEN_MODE::CUSTOM):
      return renderCustomSleepScreen();
    case (CrossPointSettings::SLEEP_SCREEN_MODE::COVER):
      return renderCoverSleepScreen();
    case (CrossPointSettings::SLEEP_SCREEN_MODE::COVER_CUSTOM):
      if (APP_STATE.lastSleepFromReader) {
        return renderCoverSleepScreen();
      } else {
        return renderCustomSleepScreen();
      }
    default:
      return renderDefaultSleepScreen();
  }
}

void SleepActivity::render(RenderLock&&) {
  // 【作用】截图支持: CMD:SCREENSHOT 的 requestUpdateAndWait() 会经本方法把休眠/关机画面重绘进
  //       渲染层帧缓冲(renderer.getFrameBuffer()), 使截图能抓到睡眠界面而非空白。
  //       原 SleepActivity 仅在 onEnter() 一次性绘制、基类 render() 为空, 导致 requestUpdateAndWait()
  //       跑空操作 -> 截图读到空/白帧缓冲。
  //       本方法复用 drawSleepScreen()(与 onEnter 完全相同的"清屏+绘制+上屏"逻辑), 不引入任何新行为;
  //       且仅在截图触发 requestUpdateAndWait() 时被渲染任务调用, 正常休眠/关机显示路径(走 onEnter)不受影响。
  // 【入参】RenderLock&& —— 渲染锁(由渲染任务持有, 本方法内绘制期间独占渲染, 无需额外使用)。
  // 【返回值】无。
  drawSleepScreen();
}

bool SleepActivity::renderImageFileSleepScreen(const std::string& path) const {
  // 文件存在性检查: 不存在则直接回退, 不进解码(解码器对象 ~17.5KB, 能省则省)。
  HalFile file;
  if (!Storage.openFileForRead("SLP", path.c_str(), file)) {
    LOG_DBG("SLP", "image sleep screen: file not found: %s", path.c_str());
    return false;
  }
  file.close();

  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  // [2026-10-23 加载反馈] 关机/休眠壁纸是大图(JPEG/PNG), 在 no-PSRAM 板上解码可能耗时数秒
  //   (实测 guofeng_moon_300k.jpg 约 3.7s)。原实现 clearScreen 后直接进入阻塞解码、期间从不推屏,
  //   于是长按电源键后屏上长时间"无响应"(上一帧残留却无任何"正在处理"提示), 用户误以为死机反复按。
  //   故在解码前先推一帧"加载中"到墨水屏, 立即给出响应反馈, 再进入阻塞解码。
  //   此帧用 HALF_REFRESH 差分上屏(从当前残留帧差分到白底+文字, 约 400ms), 不触发 GC 闪;
  //   解码完成后末尾的 displayBuffer(FULL_REFRESH) 会再以全清覆盖为最终壁纸。
  renderer.clearScreen();  // 默认(无参)=白底
  renderer.drawCenteredText(UI_12_FONT_ID, screenH / 2, tr(STR_LOADING));
  renderer.displayBuffer(HalDisplay::HALF_REFRESH);  // 立即推"加载中", 给出响应反馈
  resetTaskWatchdogIfSubscribed();                   // 推屏等待 BUSY 期间喂狗, 防 TWDT

  // 与 CMD:IMG 直写帧缓冲同款: 重新清白底(0xFF), 解码回调把每个墨点 drawPixel 直写帧缓冲并居中。
  //   直写模式(outBmp 传空 vector)仅需 ~17.5KB 解码器对象, 无需 52KB tmp + 52KB outBmp, 运行时
  //   largest≈19KB(WS 仍在跑)也能解全屏 JPEG。
  renderer.clearScreen();  // 默认(无参)=白底  (清掉刚推上的"加载中", 准备接收解码像素)
  int outW = 0, outH = 0;
  std::vector<uint8_t> dummy;  // 直写模式不需要 outBmp
  // pxCounter: 喂狗计数器。CoverImage::decodeTo1bppFromFile 内部 DecodeJPEG 是纯 CPU 循环,
  //   逐像素回调本 plot; 全屏高分辨率 JPEG 解码可能 >5s 且不主动让出 loopTask,
  //   期间 loopTask 没返回 → TWDT(5s) 触发 panic 重启(见下方崩溃栈)。故每 1024 像素喂一次看门狗。
  uint32_t pxCounter = 0;
  auto plot = [&](int ox, int oy, bool ink) {
    const int dx = (screenW - outW) / 2;  // 居中: 实际解码尺寸(≤全屏盒子)在屏中央
    const int dy = (screenH - outH) / 2;
    // drawPixel(state=true)=黑墨; ink=true 即墨点。白底上只画黑像素, 留白处保持白。
    renderer.drawPixel(dx + ox, dy + oy, ink);
    // 作用: resetTaskWatchdogIfSubscribed() —— 仅当 loopTask 已订阅 TWDT 时才 esp_task_wdt_reset(),
    //       喂狗避免解码期间被看门狗 abort。每 1024 像素一次足够(远大于 5s 窗口的安全余量)。
    if ((++pxCounter & 0x3FF) == 0) resetTaskWatchdogIfSubscribed();
  };
  // [2026-09-03] 为 Floyd–Steinberg 抖动器腾出连续 DRAM: 差分基准帧缓冲 _prevFb(52992B = 51.75KB)
  //   此刻完全闲置 —— 休眠壁纸是【一次性全屏绘制】, 画完立刻进深睡, 之后根本用不上二级缓存帧。
  //   释放它是本次 FS 能落地的关键: 直写模式虽已省掉 52KB tmp + 52KB outBmp, 但仍需
  //   "JPEG 解码器 17.5KB + FS 行缓冲 7.5KB" 同时落在最大连续块内, 而未释放时实测
  //   largest≈19KB(WebServer 等任务仍在跑)刚好卡在门槛上, 会导致 FS 缓冲分配失败回退 Bayer。
  //   安全: 释放期间若发生刷新, displayBuffer() 入口的 ensurePrevFrameBuffer() 会自动重建, 绝不崩溃。
  //   【诊断 2026-09-04】释放前后各打一次堆快照: 若 "after" 的 largest 没有比 "before" 涨约 52KB,
  //   说明这块内存没回到可供 new 使用的 DRAM region, 那 PNG 解码器(约 45KB 连续块)失败就有解释了。
  LOG_INF("SLP", "heap before release: free=%u largest=%u",
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  display.releasePrevFrameBuffer();
  LOG_INF("SLP", "heap after  release: free=%u largest=%u",
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

  // [2026-10-14] 与 ImageViewerActivity 图片预览统一显示效果: 传入照片色调映射 LUT(强双峰裁剪+提亮)
  //   + coverFit=true(满屏裁剪铺满, 不留白边), 使关机壁纸与"图片打开预览"观感完全一致。
  //   (renderImageFileSleepScreen 仅被关机壁纸路径使用: renderPowerOffWallpaper 与 /Cloud/Image 首图回退,
  //    不影响休眠画面——休眠自定义图走的是 /.aireader/sleep_wallpaper.bmp 的 renderBitmapSleepScreen。)
  const bool ok = CoverImage::decodeTo1bppFromFile(path, screenW, screenH,
                                                   /*rotate90CCW=*/false, /*invert=*/false, dummy, outW, outH,
                                                   plot,
                                                   /*gammaLut=*/CoverImage::getPhotoToneLut(),
                                                   /*halftoneDither=*/false,
                                                   /*coverFit=*/true);

  // 恢复差分基准: 重建出来的 _prevFb 是全白, 与面板上残留的旧画面不一致, 必须再调
  //   forceFullClearNext() 强制一次 GC 全清, 否则下一帧差分会拿错基准 -> 残影。
  //   分配失败(堆仍紧张)时 ensure 返回 false, 此时 displayBuffer 会走 baseless FULL 刷新, 也不崩。
  if (display.ensurePrevFrameBuffer()) {
    display.forceFullClearNext();
  }

  if (ok) {
    LOG_INF("SLP", "image sleep screen shown: %s (%dx%d)", path.c_str(), outW, outH);
    renderer.displayBuffer(HalDisplay::FULL_REFRESH);  // 全刷清残影, 把图片推到墨水屏
    return true;
  }
  // [2026-09-03] 失败日志透传 JPEGDEC 根因(err 码 + 可读含义), 便于排查"解码失败"到底是
  //   渐进式 JPEG 未解动 / CMYK·算术编码不支持(UNSUPPORTED_FEATURE) / 堆不足(ERROR_MEMORY) 等。
  //   仅对 .jpg/.jpeg 路径附加(避免 PNG 失败误读 jpeg err=0)。
  auto ciEndsWith = [&](const char* suf) {
    const size_t n = path.size(), m = strlen(suf);
    if (n < m) return false;
    for (size_t i = 0; i < m; ++i) {
      const char a = path[n - m + i], b = suf[i];
      if (a != b && a != (b ^ 0x20)) return false;  // ASCII 大小写不敏感
    }
    return true;
  };
  if (ciEndsWith(".jpg") || ciEndsWith(".jpeg")) {
    const int je = CoverImage::getLastJpegError();
    LOG_ERR("SLP", "image sleep screen decode failed: %s (jpeg err=%d %s)", path.c_str(), je, CoverImage::jpegErrorString(je));
  } else {
    LOG_ERR("SLP", "image sleep screen decode failed: %s", path.c_str());
  }
  return false;  // 不在此上屏, 交由 onEnter 回退到原 SETTINGS 逻辑(避免双重刷新)
}

bool SleepActivity::renderImageFileSleepScreenWithFallback(const std::string& path) const {
  // 【作用】PNG/JPEG 关机壁纸统一渲染入口(两级降级)。
  // 【入参】path — 图片绝对路径。
  // 【返回值】bool — true=已上屏; false=两级都失败(调用方回退默认封面)。
  // ① CoverImage 直写路径: 快(解码即绘), JPEG 解码器 ~17.5KB 在碎片化堆里通常放得下;
  //   失败时 renderImageFileSleepScreen 内部已打失败日志(含 jpeg err 码透传), 此处不重复打。
  if (renderImageFileSleepScreen(path)) {
    return true;
  }
  // ② PNG 专用低堆兜底: PNGdec 解码器对象 ~47KB 是连续内存硬墙, 关机时刻堆碎片化
  //   (2026-09-03 实测 largest=31732 < 47KB+2KB)时 ①的堆水位检查直接 skip。仅对 .png 走兜底
  //   (JPEG 解码器小, ①失败说明文件本身有问题, 兜底也救不了, 省去无谓的几秒转换)。
  if (FsHelpers::hasPngExtension(path) && renderPngFileSleepScreenLowHeap(path)) {
    return true;
  }
  return false;
}

bool SleepActivity::renderPngFileSleepScreenLowHeap(const std::string& path) const {
  // 【作用】PNG 壁纸低堆兜底渲染。CoverImage 直写路径依赖 PNGdec 解码器对象(~47KB 连续 DRAM,
  //        其中 ucZLIB[32768+inflate_state] 占 ~42KB, 见 PNGdec.h:159), 关机时刻堆碎片化时
  //        必然放不下。本方法改走 PngToBmpConverter 流式转换管线(自实现 inflate, 不用 PNGdec):
  //        InflateStream::init 优先从 buildscratch 借用区(此处=借出的帧缓冲)拿 inflate 状态
  //        (~11KB)+32KB 滑窗(见 lib/miniz/src/InflateStream.cpp:28), 借用期间这两块【零堆消耗】;
  //        转换器自身的行缓冲(currentRow/previousRow/grayRow/rowBuffer/抖动器)合计 ~10KB,
  //        31KB 最大块容纳有余 —— 实测 skip 现场可以照常工作。
  //        产物 2-bit BMP 由 Bitmap+renderBitmapSleepScreen 上屏(与 sleep_wallpaper.bmp 同管线)。
  // 【入参】path — 源 PNG 绝对路径。
  // 【返回值】bool — true=已上屏; false=转换/解析/渲染失败(调用方回退默认封面)。
  // 临时 BMP 落盘路径: /.aireader/ 是本工程持久化根目录(recent.json 同级), 目录必然存在;
  //   每次关机覆盖重写, 不做缓存(缓存失效判断复杂, 留作后续优化)。
  // [2026-09-04] 优先走【1-bit 缓存 + 单级 FS 误差扩散】新管线(产物即最终位图, 可缓存复用):
  //   ① 缓存命中 -> 读缓存 BMP 直接上屏(秒开, 无任何解码);
  //   ② 未命中   -> PNG 转 1-bit(FS 单级抖动, 不经 2-bit 中间态)并落盘缓存后上屏;
  //   ③ ①②都失败(SD 只读 / 转换异常 / 解析失败) -> 落到下面原有的 2-bit 管线兜底。
  //   这样即使新链路在某张图上出问题, 也只是退化成旧行为, 不会变成"壁纸显示不出来"。
  if (renderCached1BitWallpaper(path)) {
    return true;
  }
  if (buildAndRender1BitWallpaper(path)) {
    return true;
  }
  LOG_INF("SLP", "power off wallpaper: 1-bit pipeline unavailable, fallback to 2-bit pipeline");

  constexpr const char* kTmpBmp = "/.aireader/poweroff_wallpaper_tmp.bmp";
  // 作用: Storage.openFileForRead("SLP", path, src) — 只读打开源 PNG; 失败=文件被删/卡未挂载。
  HalFile src;
  if (!Storage.openFileForRead("SLP", path.c_str(), src)) {
    LOG_ERR("SLP", "power off wallpaper (low-heap): open src failed: %s", path.c_str());
    return false;
  }
  // 作用: Storage.openFileForWrite("SLP", kTmpBmp, dst) — 覆盖写打开临时 BMP 输出文件。
  HalFile dst;
  if (!Storage.openFileForWrite("SLP", kTmpBmp, dst)) {
    LOG_ERR("SLP", "power off wallpaper (low-heap): open dst failed: %s", kTmpBmp);
    src.close();
    return false;
  }
  bool converted = false;
  {
    // 作用: GfxRenderer::FrameBufferLoan(RAII) — 构造时把帧缓冲(3.98"=52992B / 4.2"=48000B)
    //       "原地借出"给 buildscratch 注册表, InflateStream::init 优先从中拿 state+window;
    //       析构时归还(恢复白屏)。借用期间帧缓冲内容被转换器当 scratch 破坏, 归还后由
    //       renderBitmapSleepScreen 的 clearScreen 全量重画, 不会残留脏数据。
    //       若外层已有借出(嵌套), 本 loan 自动 inert(不重复借出), InflateStream 回退堆分配。
    GfxRenderer::FrameBufferLoan loan(renderer);
    // 作用: PngToBmpConverter::pngFileToBmpStream(src, dst, crop=true) — PNG 流式解码
    //       (支持 RGB/RGBA/灰度/调色板/16bit, 拒绝隔行) + Atkinson 抖动 -> 2-bit BMP,
    //       目标尺寸 = display 高x宽(portrait 全屏, 4.2"=480x800 / 3.98"=552x768), crop=true
    //       铺满裁剪。内部每 8 行 vTaskDelay(1) 让出 CPU, 不会触发 TWDT。
    converted = PngToBmpConverter::pngFileToBmpStream(src, dst, /*crop=*/true);
    // [2026-09-08 自愈重试] 与 1-bit 管线同因同策: 偶发首转失败(SD 瞬时读错/时序未稳),
    //   300ms 后新句柄重开重转一次; kTmpBmp 走 O_TRUNC 截断, 覆盖半截产物。
    //   重试留在 loan 作用域内, 理由同上(inflate 滑窗借用帧缓冲)。
    if (!converted) {
      LOG_INF("SLP", "power off wallpaper (low-heap): first attempt failed, retry once after 300ms: %s",
              path.c_str());
      delay(300);  // 作用: Arduino delay — 让出 CPU 并给 SD 读时序一个稳定窗口
      src.close();
      dst.close();
      // 作用: Storage.openFileForRead/openFileForWrite — 全新句柄重开源 PNG 与临时 BMP(截断)。
      if (Storage.openFileForRead("SLP", path.c_str(), src) &&
          Storage.openFileForWrite("SLP", kTmpBmp, dst)) {
        converted = PngToBmpConverter::pngFileToBmpStream(src, dst, /*crop=*/true);
        LOG_INF("SLP", "power off wallpaper (low-heap): retry %s", converted ? "succeeded" : "failed too");
      } else {
        LOG_ERR("SLP", "power off wallpaper (low-heap): reopen for retry failed: %s", path.c_str());
        src.close();
        dst.close();
      }
    }
  }  // loan 析构: 归还帧缓冲(白屏), 堆上状态由 InflateStream::deinit + 转换器内部释放
  src.close();
  dst.flush();  // 作用: HalFile::flush() — 把用户态缓冲刷进 SD, 确保下方重读拿到完整文件
  dst.close();
  if (!converted) {
    LOG_ERR("SLP", "power off wallpaper (low-heap) convert failed: %s", path.c_str());
    return false;
  }
  LOG_INF("SLP", "power off wallpaper (low-heap) converted: %s -> %s", path.c_str(), kTmpBmp);
  // 作用: 重新打开转换产物, 走与 sleep_wallpaper.bmp 完全相同的 Bitmap 渲染路径。
  HalFile bmpFile;
  if (!Storage.openFileForRead("SLP", kTmpBmp, bmpFile)) {
    LOG_ERR("SLP", "power off wallpaper (low-heap): reopen bmp failed: %s", kTmpBmp);
    return false;
  }
  // 作用: Bitmap(bmpFile, dithering=true) — 以"逐行从 SD 流式读 + 抖动"模式包装 BMP 文件
  //       (2-bit 灰度 -> 1bpp), 不整文件读入堆; parseHeaders() 校验 BMP 头合法性。
  Bitmap bitmap(bmpFile, /*dithering=*/true);
  if (bitmap.parseHeaders() != BmpReaderError::Ok) {
    LOG_ERR("SLP", "power off wallpaper (low-heap) bmp parse failed");
    bmpFile.close();
    return false;
  }
  // 作用: renderBitmapSleepScreen(bitmap) — clearScreen + 按比例缩放/裁剪绘制 + displayBuffer
  //       (HALF_REFRESH), 与 renderCustomSleepScreen 的 BMP 壁纸渲染完全同路径。
  renderBitmapSleepScreen(bitmap);
  bmpFile.close();
  return true;
}

// 【作用】1-bit 壁纸缓存【读取侧】: 命中则直接把缓存 BMP 上屏, 跳过十几秒的 PNG 流式转换。
//         【命中条件】三个都要满足, 任一不满足都返回 false 让调用方现场重转:
//           ① 缓存 BMP 文件能打开;      ② 标识文件能打开;
//           ③ 标识文件内容【逐字节等于】当前源路径 —— 这是失效判定的核心: 用户换壁纸后
//              路径必然变化, 标识就不匹配, 自动重转, 不会显示上一张图的残留。
// 【入参】path — 源 PNG 绝对路径。
// 【返回值】bool — true=缓存命中且已上屏; false=未命中或上屏失败。
bool SleepActivity::renderCached1BitWallpaper(const std::string& path) const {
  // 作用: Storage.openFileForRead(tag, p, f) -> bool, 只读打开; 失败=文件不存在/卡未挂载。
  //   先开标识文件: 它最小(路径文本), 打不开就说明从未缓存过, 无需再去开 BMP。
  HalFile tagFile;
  if (!Storage.openFileForRead("SLP", kWallpaper1BitCacheTag, tagFile)) {
    LOG_DBG("SLP", "wallpaper cache: no tag file (first run), will convert");
    return false;
  }
  // 作用: HalFile::size() -> size_t, 返回文件字节数; 用于按实际长度一次性读出标识内容。
  const size_t tagLen = tagFile.size();
  // 防御: 标识为空或与当前路径长度不符 -> 必然不匹配, 直接判未命中(省掉一次读)。
  if (tagLen == 0 || tagLen != path.size()) {
    tagFile.close();
    LOG_INF("SLP", "wallpaper cache: tag len %u != path len %u, stale", (unsigned)tagLen, (unsigned)path.size());
    return false;
  }
  // 作用: HalFile::read(void* buf, size_t count) -> int, 读 count 字节到 buf, 返回实际读到的字节数。
  std::string tag(tagLen, '\0');
  const int got = tagFile.read(&tag[0], tagLen);
  tagFile.close();
  if (got != static_cast<int>(tagLen) || tag != path) {
    LOG_INF("SLP", "wallpaper cache: stale (cached src differs), will re-convert");
    return false;
  }

  // 标识匹配 -> 打开缓存 BMP, 走与 sleep_wallpaper.bmp 相同的 Bitmap 渲染路径。
  HalFile bmpFile;
  if (!Storage.openFileForRead("SLP", kWallpaper1BitCacheBmp, bmpFile)) {
    LOG_INF("SLP", "wallpaper cache: tag matched but bmp missing, will re-convert");
    return false;
  }
  // 作用: Bitmap(file, dithering=true) — 逐行从 SD 流式读, 不整文件进堆。
  //   注意: 1-bit BMP 展开后只有 0/3 两值, 抖动器对纯黑白输入是空操作(误差恒为 0),
  //   且 renderBitmapSleepScreen 内部已按 getBpp()<=1 改走 drawBitmap1Bit 精确还原。
  Bitmap bitmap(bmpFile, /*dithering=*/true);
  if (bitmap.parseHeaders() != BmpReaderError::Ok) {
    LOG_ERR("SLP", "wallpaper cache: bmp parse failed, will re-convert");
    bmpFile.close();
    return false;
  }
  LOG_INF("SLP", "wallpaper cache HIT: %s -> %s (%ux%u, %u bpp)", path.c_str(), kWallpaper1BitCacheBmp,
          (unsigned)bitmap.getWidth(), (unsigned)bitmap.getHeight(), (unsigned)bitmap.getBpp());
  renderBitmapSleepScreen(bitmap);
  bmpFile.close();
  return true;
}

// 【作用】1-bit 壁纸缓存【写入侧】: PNG -> 1-bit BMP(单级 FS 误差扩散)落盘 + 写源路径标识 + 上屏。
//         【为什么是 1-bit 而不是沿用 2-bit】e39p1 是 SSD1680 纯 B/W 屏, 没有灰度能力:
//         2-bit(4 级灰阶)只是中间态, 最终还得再量化一次到 1bpp —— 等于抖两遍(第二遍还是
//         噪声抖动, 会在已抖过的图上再撒随机点)。这里一步到位产 1bpp, 只抖一次(Floyd–Steinberg),
//         且因为产物直接就是最终位图, 落盘后每次关机只需"读文件 + 铺屏", 不再有任何解码。
// 【入参】path — 源 PNG 绝对路径。
// 【返回值】bool — true=转换并上屏成功; false=打开/转换/解析失败(调用方回退 2-bit 管线)。
bool SleepActivity::buildAndRender1BitWallpaper(const std::string& path) const {
  // 【目标尺寸必须与 2-bit 管线完全同源】PngToBmpConverter::pngFileToBmpStream 内部就是
  //   `targetWidth = display.getDisplayHeight(); targetHeight = display.getDisplayWidth();`
  //   (见 PngToBmpConverter.cpp), 即"物理高作宽、物理宽作高"(面板原生 768x552 横置,
  //   portrait 铺屏需要 552x768)。此处【刻意】沿用同一表达式而不用 renderer.getScreenWidth/Height:
  //   后者随 GfxRenderer::Orientation 变化(横屏会返回 768x552), 一旦朝向不是 Portrait,
  //   1-bit 缓存 BMP 就会与 2-bit 产物尺寸不一致, 上屏后触发缩放变成 letterbox(上下留白)。
  //   用 display 物理尺寸可彻底消除对朝向的依赖。
  const int screenW = display.getDisplayHeight();
  const int screenH = display.getDisplayWidth();

  HalFile src;
  // 作用: Storage.openFileForRead("SLP", path, src) -> bool, 只读打开源 PNG。
  if (!Storage.openFileForRead("SLP", path.c_str(), src)) {
    LOG_ERR("SLP", "1-bit wallpaper: open src failed: %s", path.c_str());
    return false;
  }
  // [2026-09-04 耗时打点] 首次转换实测 ~15.6s(2-bit 时代), 但静态核算各相(inflate+unfilter+缩放
  //   +抖动+SD 写)合计理论只有 ~2-4s, 差距未解释。此处按相打点, 下次实机 log 即可定位瓶颈:
  //   srcSize = 源 PNG 字节数(决定 inflate 输入量/SD 读次数), t0 = 转换总耗时起点。
  const uint32_t t0 = millis();  // 作用: Arduino millis() -> 开机以来毫秒数(自由运行, 约 49.7 天回绕)
  const size_t srcSize = src.size();
  LOG_INF("SLP", "1-bit wallpaper: converting %s (%u bytes)", path.c_str(), (unsigned)srcSize);
  HalFile dst;
  // 作用: Storage.openFileForWrite("SLP", ..., dst) -> bool, 覆盖写打开缓存 BMP。
  if (!Storage.openFileForWrite("SLP", kWallpaper1BitCacheBmp, dst)) {
    LOG_ERR("SLP", "1-bit wallpaper: open cache dst failed: %s", kWallpaper1BitCacheBmp);
    src.close();
    return false;
  }

  bool converted = false;
  {
    // 作用: GfxRenderer::FrameBufferLoan(RAII) — 把帧缓冲(3.98"=52992B)借给 buildscratch 注册表,
    //   InflateStream::init 优先从中拿 inflate 状态(~11KB)+32KB 滑窗, 借用期间这两块【零堆消耗】;
    //   析构时归还(白屏)。借用期间帧缓冲被当 scratch 破坏, 归还后由 renderBitmapSleepScreen 重画。
    //   若外层已有借出(嵌套), 本 loan 自动 inert, InflateStream 回退堆分配。
    GfxRenderer::FrameBufferLoan loan(renderer);
    // 作用: PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(src, dst, maxW, maxH) -> bool,
    //   PNG 流式解码 + Floyd–Steinberg 单级误差扩散 -> 1-bit BMP 写入 dst, 目标尺寸 = 屏幕高宽
    //   (portrait 全屏), crop=true 铺满裁剪。内部每 8 行喂狗(见 yieldDuringDecode), 不会触发 TWDT。
    converted = PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(src, dst, screenW, screenH);
    // [2026-09-08 自愈重试] 实机偶发同一张 PNG 第一次转换在 scanline 0 即失败(候选根因:
    //   SD 瞬时读错 / 数据时序未稳), 重开重读往往就能过。失败后等 300ms, 以全新句柄重开
    //   src/dst 重转一次(dst 走 O_TRUNC 截断, 覆盖首次留下的半截 BMP)。只重试一次,
    //   二次仍败则按原逻辑回退 2-bit 管线兜底, 不无限重试拖慢关机。
    // 重试必须留在本 loan 作用域内: inflate 状态+32KB 滑窗仍需从帧缓冲借, 出了作用域就回退堆分配。
    if (!converted) {
      LOG_INF("SLP", "1-bit wallpaper: first attempt failed, retry once after 300ms: %s", path.c_str());
      delay(300);  // 作用: Arduino delay — 让出 CPU 并给 SD 读时序一个稳定窗口
      src.close();
      dst.close();
      // 作用: Storage.openFileForRead/openFileForWrite — 全新句柄重开源 PNG 与缓存 BMP(截断)。
      if (Storage.openFileForRead("SLP", path.c_str(), src) &&
          Storage.openFileForWrite("SLP", kWallpaper1BitCacheBmp, dst)) {
        converted = PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(src, dst, screenW, screenH);
        LOG_INF("SLP", "1-bit wallpaper: retry %s", converted ? "succeeded" : "failed too");
      } else {
        LOG_ERR("SLP", "1-bit wallpaper: reopen for retry failed: %s", path.c_str());
        src.close();
        dst.close();
      }
    }
  }  // loan 析构: 归还帧缓冲
  src.close();
  // 作用: HalFile::flush() — 把用户态缓冲刷进 SD, 确保下方重读能拿到完整文件。
  dst.flush();
  dst.close();
  // 转换总耗时(含 SD 读 PNG + inflate + unfilter + 缩放 + FS 抖动 + SD 写 BMP)。
  //   若实测仍 >5s, 结合上面 srcSize 可判断是不是 SD 小块读(2KB/次)在拖累 —— 届时把 readBuf
  //   提到 8~16KB 或给 HalFile 加预读即可, 属独立优化, 不阻塞本管线。
  LOG_INF("SLP", "1-bit wallpaper: convert done in %u ms -> %s", (unsigned)(millis() - t0),
          kWallpaper1BitCacheBmp);

  if (!converted) {
    LOG_ERR("SLP", "1-bit wallpaper: convert failed: %s", path.c_str());
    return false;
  }

  // 作用: 写源路径标识文件。Print::print(const char*) 逐字节写入(0 结尾不算长度, 与上面
  //   size()==path.size() 的比对约定一致)。写失败不致命: 下次会重新转换, 只是丢了缓存加速。
  {
    HalFile tagOut;
    if (Storage.openFileForWrite("SLP", kWallpaper1BitCacheTag, tagOut)) {
      tagOut.print(path.c_str());
      tagOut.flush();
      tagOut.close();
    } else {
      LOG_ERR("SLP", "1-bit wallpaper: write cache tag failed: %s", kWallpaper1BitCacheTag);
    }
  }

  LOG_INF("SLP", "1-bit wallpaper: converted %s -> %s (%dx%d)", path.c_str(), kWallpaper1BitCacheBmp, screenW,
          screenH);

  // 渲染刚写好的缓存 BMP: 直接复用读取侧逻辑(此时标识刚写好, 必然命中)。
  return renderCached1BitWallpaper(path);
}

void SleepActivity::renderCustomSleepScreen() const {
  // [2026-08-12] 优先渲染"Set Sleep Image"选中的壁纸 /.crosspoint/sleep_wallpaper.bmp。
  // 该文件由 SleepImagePickerActivity 在用户确认时生成(所选图经 Png/Jpeg 转换器或拷贝而来)。
  // 放在最前:用户明确选定后,其优先级高于旧的 /sleep.bmp 与 /.sleep 随机逻辑。
  HalFile wallFile;
  if (Storage.openFileForRead("SLP", "/.aireader/sleep_wallpaper.bmp", wallFile)) {
    Bitmap bitmap(wallFile, true);
    if (bitmap.parseHeaders() == BmpReaderError::Ok) {
      LOG_DBG("SLP", "Loading selected sleep wallpaper: /.crosspoint/sleep_wallpaper.bmp");
      renderBitmapSleepScreen(bitmap);
      wallFile.close();
      return;
    }
    wallFile.close();
  }

  // Check if we have a /.sleep (preferred) or /sleep directory
  const char* sleepDir = nullptr;
  auto dir = Storage.open("/.sleep");

  // Look for sleep.bmp on the root of the sd card to determine if we should
  // render a custom sleep screen instead of the default.
  // This takes priority over the /sleep folder.
  HalFile file;
  if (Storage.openFileForRead("SLP", "/sleep.bmp", file)) {
    Bitmap bitmap(file, true);
    if (bitmap.parseHeaders() == BmpReaderError::Ok) {
      LOG_DBG("SLP", "Loading: /sleep.bmp");
      renderBitmapSleepScreen(bitmap);
      file.close();
      if (dir) dir.close();
      return;
    }
    file.close();
  }

  if (dir && dir.isDirectory()) {
    sleepDir = "/.sleep";
  } else {
    dir = Storage.open("/sleep");
    if (dir && dir.isDirectory()) {
      sleepDir = "/sleep";
    }
  }

  if (sleepDir) {
    std::vector<std::string> files;
    char name[500];
    // collect all valid BMP files
    for (auto dirFile = dir.openNextFile(); dirFile; dirFile = dir.openNextFile()) {
      if (dirFile.isDirectory()) {
        dirFile.close();
        continue;
      }
      dirFile.getName(name, sizeof(name));
      auto filename = std::string(name);
      if (filename[0] == '.') {
        dirFile.close();
        continue;
      }

      if (!FsHelpers::hasBmpExtension(filename)) {
        LOG_DBG("SLP", "Skipping non-.bmp file name: %s", name);
        dirFile.close();
        continue;
      }
      Bitmap bitmap(dirFile);
      if (bitmap.parseHeaders() != BmpReaderError::Ok) {
        LOG_DBG("SLP", "Skipping invalid BMP file: %s", name);
        dirFile.close();
        continue;
      }
      files.emplace_back(filename);
      dirFile.close();
    }
    const auto numFiles = files.size();
    if (numFiles > 0) {
      // Pick a random wallpaper, excluding recently shown ones.
      // Window: up to SLEEP_RECENT_COUNT entries, capped at numFiles-1.
      const uint16_t fileCount = static_cast<uint16_t>(std::min(numFiles, static_cast<size_t>(UINT16_MAX)));
      const uint8_t window =
          static_cast<uint8_t>(std::min(static_cast<size_t>(APP_STATE.recentSleepFill), numFiles - 1));
      auto randomFileIndex = static_cast<uint16_t>(random(fileCount));
      for (uint8_t attempt = 0; attempt < 20 && APP_STATE.isRecentSleep(randomFileIndex, window); attempt++) {
        randomFileIndex = static_cast<uint16_t>(random(fileCount));
      }
      APP_STATE.pushRecentSleep(randomFileIndex);
      APP_STATE.saveToFile();
      const auto filename = std::string(sleepDir) + "/" + files[randomFileIndex];
      HalFile randFile;
      if (Storage.openFileForRead("SLP", filename, randFile)) {
        LOG_DBG("SLP", "Randomly loading: %s/%s", sleepDir, files[randomFileIndex].c_str());
        delay(100);
        Bitmap bitmap(randFile, true);
        if (bitmap.parseHeaders() == BmpReaderError::Ok) {
          renderBitmapSleepScreen(bitmap);
          randFile.close();
          dir.close();
          return;
        }
        randFile.close();
      }
    }
  }
  if (dir) dir.close();

  renderDefaultSleepScreen();
}

// Sleep screens paint with a single HALF refresh (stock parity): the OEM X4
// firmware's only clean refresh in normal operation is the single-pass 0xD7
// sequence, used once for the sleep image. It never runs the multi-flash GC
// waveform (0xF7) that FULL_REFRESH selects (#2471's blinking complaint).
// [E39P1_JLX] 前置声明块: drawCoverFullScreen 本体在文件下方匿名 namespace(~L1090),
//   而 renderDefaultSleepScreen 在其之前定义且 JLX 分支要调用它 —— 同一 TU 的多个匿名
//   namespace 块是同一个 internal-linkage namespace, 前置声明即可先引用后定义。
namespace {
#ifdef E39P1_JLX
// JLX 默认休眠图片的逻辑尺寸(须与 src/images/DefaultSleepCoverJLX.h 数组尺寸一致: 552x768 满屏)。
constexpr int kJlxCoverW = 552;
constexpr int kJlxCoverH = 768;
// 前置声明: 位图逐像素铺满全屏辅助(本体见下方匿名 namespace, 含逐行喂狗)。
void drawCoverFullScreen(const GfxRenderer& renderer, const uint8_t bitmap[], const int w, const int h);
#endif
}  // namespace

void SleepActivity::renderDefaultSleepScreen() const {
  // 【作用】默认休眠屏。[E39P1_JLX] 定制(env:e39p1_jlx, -DE39P1_JLX=1): 不再整屏涂黑, 改为显示
  //         内置 QR 说明图(DefaultSleepCoverJLX, 552x768 1bpp, 与逻辑视口同尺寸) —— 该图的用途是
  //         休眠时把"按键/充电口/卡槽说明 + 配对 QR"常驻屏上。其它 env 保持原行为: 整屏涂黑,
  //         不绘制任何 Logo / 文字, 进入纯黑休眠态。
  // 【入参】无（const 方法；只读 renderer 的帧缓冲与显示接口，不改动任何设置）。
  // 【返回值】无。
#ifdef E39P1_JLX
  // 作用: clearScreen()(无参 = 0xFF) 铺白底; 之后只画墨点, 留白处保持白。
  renderer.clearScreen();
  // 作用: drawCoverFullScreen(见文件下方匿名 namespace) —— 把 1bpp MSB-first 位图逐像素铺满
  //       全屏(drawPixel 内部走 rotateCoordinates, 无需旋转预编码); 每行喂狗防 TWDT。
  drawCoverFullScreen(renderer, DefaultSleepCoverJLX, kJlxCoverW, kJlxCoverH);
  // 作用: displayBuffer(HALF_REFRESH) 单程刷新上屏(不走 GC 多闪波形), 与原休眠画面刷新方式一致。
  renderer.displayBuffer(HalDisplay::HALF_REFRESH);
#else
  // 作用: clearScreen(0x00) 将整块帧缓冲写满 0x00（E-Ink 约定 0 = 黑/墨水），
  //        不再调用 drawImage(Logo120) 也不 drawCenteredText，实现"什么都不显示"。
  renderer.clearScreen(0x00);
  // 作用: displayBuffer(HALF_REFRESH) 把当前帧缓冲(全黑)以半刷方式刷入电子墨水屏；
  //        与原实现保持一致用 HALF_REFRESH，避免全刷闪屏。
  renderer.displayBuffer(HalDisplay::HALF_REFRESH);
#endif
}

void SleepActivity::renderBitmapSleepScreen(const Bitmap& bitmap) const {
  int x, y;
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  float cropX = 0, cropY = 0;

  LOG_DBG("SLP", "bitmap %d x %d, screen %d x %d", bitmap.getWidth(), bitmap.getHeight(), pageWidth, pageHeight);
  if (bitmap.getWidth() > pageWidth || bitmap.getHeight() > pageHeight) {
    // image will scale, make sure placement is right
    float ratio = static_cast<float>(bitmap.getWidth()) / static_cast<float>(bitmap.getHeight());
    const float screenRatio = static_cast<float>(pageWidth) / static_cast<float>(pageHeight);

    LOG_DBG("SLP", "bitmap ratio: %f, screen ratio: %f", ratio, screenRatio);
    if (ratio > screenRatio) {
      // image wider than viewport ratio, scaled down image needs to be centered vertically
      if (SETTINGS.sleepScreenCoverMode == CrossPointSettings::SLEEP_SCREEN_COVER_MODE::CROP) {
        cropX = 1.0f - (screenRatio / ratio);
        LOG_DBG("SLP", "Cropping bitmap x: %f", cropX);
        ratio = (1.0f - cropX) * static_cast<float>(bitmap.getWidth()) / static_cast<float>(bitmap.getHeight());
      }
      x = 0;
      y = std::round((static_cast<float>(pageHeight) - static_cast<float>(pageWidth) / ratio) / 2);
      LOG_DBG("SLP", "Centering with ratio %f to y=%d", ratio, y);
    } else {
      // image taller than viewport ratio, scaled down image needs to be centered horizontally
      if (SETTINGS.sleepScreenCoverMode == CrossPointSettings::SLEEP_SCREEN_COVER_MODE::CROP) {
        cropY = 1.0f - (ratio / screenRatio);
        LOG_DBG("SLP", "Cropping bitmap y: %f", cropY);
        ratio = static_cast<float>(bitmap.getWidth()) / ((1.0f - cropY) * static_cast<float>(bitmap.getHeight()));
      }
      x = std::round((static_cast<float>(pageWidth) - static_cast<float>(pageHeight) * ratio) / 2);
      y = 0;
      LOG_DBG("SLP", "Centering with ratio %f to x=%d", ratio, x);
    }
  } else {
    // center the image
    x = (pageWidth - bitmap.getWidth()) / 2;
    y = (pageHeight - bitmap.getHeight()) / 2;
  }

  LOG_DBG("SLP", "drawing to %d x %d", x, y);
  renderer.clearScreen();

  const bool hasGreyscale = bitmap.hasGreyscale() &&
                            SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::NO_FILTER;

  // [2026-09-04] renderMode 是 GfxRenderer 的【成员状态】, 不是调用参数 —— 只在本文件 line 534
  //   (灰度第二遍之后) 复原成 BW, 而那个复原点在 `hasGreyscale && supportsGrayscale()` 分支内部,
  //   e39p1 纯 B/W 屏(supportsGrayscale()=false)根本进不去。若 EpubReaderActivity 的灰度解码
  //   中途 return 而未走到它自己的 setRenderMode(BW) 复原, 这里就会带着 GRAYSCALE_* 残留进入
  //   drawBitmap —— 于是 drawBitmap 的 `renderMode == BW` 分支整段被跳过, 壁纸直接画错/不显示。
  //   休眠屏永远是纯 B/W 输出, 故在绘制前显式钉死 BW, 不依赖上游是否复原。
  renderer.setRenderMode(GfxRenderer::BW);

  // [2026-09-04] 1-bit BMP 必须走 drawBitmap1Bit, 不能走 drawBitmap —— 否则是我上一版引入的回归。
  //   drawBitmap 的 BW 分支把 2-bit 值经 kGray2BitLut 还原成灰度、再做全范围噪声抖动, 那是为
  //   【2-bit 灰阶 BMP】设计的还原链路(见 GfxRenderer.cpp)。1-bit BMP 经 readNextRow 展开后
  //   只有 0(黑) 与 3(白) 两值 —— USE_BRIGHTNESS=false 时 adjustPixel 是恒等变换, 抖动器对
  //   纯 0/255 输入误差恒为 0、不产生任何扩散, 所以这两个值确实是精确的。若仍套一次噪声抖动,
  //   纯黑会被撒上白噪点、纯白被撒上黑噪点 -> 整屏砂砾感(这正是 1-bit 壁纸不能走 drawBitmap 的原因)。
  //   drawBitmap1Bit 的判据 `val < 3` 对 1-bit 输入是【精确 1:1 还原】, 不引入任何额外处理。
  if (bitmap.getBpp() <= 1) {
    renderer.drawBitmap1Bit(bitmap, x, y, pageWidth, pageHeight);
  } else {
    renderer.drawBitmap(bitmap, x, y, pageWidth, pageHeight, cropX, cropY);
  }
  // 作用: resetTaskWatchdogIfSubscribed() —— 本函数是同文件里三个图片渲染函数中【唯一】没喂狗的那个
  //   (另两个正确范例见 line 171 JPEG/PNG 逐像素解码回调、line 634 内置封面逐行铺屏)。
  //   drawBitmap 内部已逐行喂狗, 这里再补一次用于兜住超宽图的单行抖动开销。
  resetTaskWatchdogIfSubscribed();

  if (SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::INVERTED_BLACK_AND_WHITE) {
    renderer.invertScreen();          // 整帧 52992 字节逐字节翻转, 低主频下是毫秒~百毫秒级
    resetTaskWatchdogIfSubscribed();  // 翻转完再喂一次
  }

  // 推屏前喂狗: displayBuffer / displayGrayscaleBase 会【同步】等 BUSY(EpdBus::waitBusy 上限 30s),
  //   该等待内部不喂狗(只有 delay(1)), 故必须在进入前先把狗喂饱。
  resetTaskWatchdogIfSubscribed();
  if (hasGreyscale) {
    // OEM grayscale pipeline base. Must stay HALF: the gray nudge LUT is
    // calibrated against the pixel state the single-pass HALF waveform leaves
    // behind. A FULL (GC) base parks pixels in a different charge state and
    // the differential nudge then lands unevenly (blotchy noise in gray areas).
    renderer.displayGrayscaleBase(HalDisplay::HALF_REFRESH);
  } else {
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
  }

  // [方案B 2026-08-01] 纯 B/W 面板(supportsGrayscale()=false)无灰度路径：其 copyGrayscale*/
  // displayGrayBuffer 均为空操作，进入此分支只会把已显示的 B/W 休眠图清黑。无灰度能力时跳过 AA，
  // 保留上面 displayGrayscaleBase/displayBuffer(HALF_REFRESH) 已送出的纯黑白休眠屏。
  if (hasGreyscale && renderer.supportsGrayscale()) {
    bitmap.rewindToData();
    renderer.clearScreen(0x00);
    renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
    renderer.drawBitmap(bitmap, x, y, pageWidth, pageHeight, cropX, cropY);
    renderer.copyGrayscaleLsbBuffers();
    resetTaskWatchdogIfSubscribed();  // 灰度第二遍解码完成(L 平面)

    bitmap.rewindToData();
    renderer.clearScreen(0x00);
    renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
    renderer.drawBitmap(bitmap, x, y, pageWidth, pageHeight, cropX, cropY);
    renderer.copyGrayscaleMsbBuffers();
    resetTaskWatchdogIfSubscribed();  // 灰度第三遍解码完成(H 平面)

    renderer.displayGrayBuffer();
    renderer.setRenderMode(GfxRenderer::BW);
  }
}

void SleepActivity::renderCoverSleepScreen() const {
  void (SleepActivity::*renderNoCoverSleepScreen)() const;
  switch (SETTINGS.sleepScreen) {
    case (CrossPointSettings::SLEEP_SCREEN_MODE::COVER_CUSTOM):
      renderNoCoverSleepScreen = &SleepActivity::renderCustomSleepScreen;
      break;
    default:
      renderNoCoverSleepScreen = &SleepActivity::renderDefaultSleepScreen;
      break;
  }

  if (APP_STATE.openEpubPath.empty()) {
    return (this->*renderNoCoverSleepScreen)();
  }

  std::string coverBmpPath;
  bool cropped = SETTINGS.sleepScreenCoverMode == CrossPointSettings::SLEEP_SCREEN_COVER_MODE::CROP;

  // Check if the current book is XTC, TXT, or EPUB
  if (FsHelpers::hasXtcExtension(APP_STATE.openEpubPath)) {
    // Handle XTC file
    Xtc lastXtc(APP_STATE.openEpubPath, "/.aireader");
    if (!lastXtc.load()) {
      LOG_ERR("SLP", "Failed to load last XTC");
      return (this->*renderNoCoverSleepScreen)();
    }

    if (!lastXtc.generateCoverBmp()) {
      LOG_ERR("SLP", "Failed to generate XTC cover bmp");
      return (this->*renderNoCoverSleepScreen)();
    }

    coverBmpPath = lastXtc.getCoverBmpPath();
  } else if (FsHelpers::hasTxtExtension(APP_STATE.openEpubPath)) {
    // Handle TXT file - looks for cover image in the same folder
    Txt lastTxt(APP_STATE.openEpubPath, "/.aireader");
    if (!lastTxt.load()) {
      LOG_ERR("SLP", "Failed to load last TXT");
      return (this->*renderNoCoverSleepScreen)();
    }

    if (!lastTxt.generateCoverBmp()) {
      LOG_ERR("SLP", "No cover image found for TXT file");
      return (this->*renderNoCoverSleepScreen)();
    }

    coverBmpPath = lastTxt.getCoverBmpPath();
  } else if (FsHelpers::hasEpubExtension(APP_STATE.openEpubPath)) {
    // Handle EPUB file
    Epub lastEpub(APP_STATE.openEpubPath, "/.aireader");
    // [A+B fix 2026-09-14] Plan A: 借出帧缓冲 48KB 给 Epub 构建(book.bin 重建)与封面解压
    // (封面图走 streaming inflate, 需 32KB 滑窗)。睡眠屏封面生成期间不向面板绘制, 借出期面板
    // 保持最后一帧; 归还后帧缓冲置白, 由后续封面铺屏 clearScreen 重画, 无残留。
    {
      GfxRenderer::FrameBufferLoan loan(renderer);
      // Skip loading css since we only need metadata here
      if (!lastEpub.load(true)) {
        LOG_ERR("SLP", "Failed to load last epub");
        return (this->*renderNoCoverSleepScreen)();
      }

      if (!lastEpub.generateCoverBmp(cropped)) {
        LOG_ERR("SLP", "Failed to generate cover bmp");
        return (this->*renderNoCoverSleepScreen)();
      }
    }

    coverBmpPath = lastEpub.getCoverBmpPath(cropped);
  } else if (FsHelpers::hasMobiExtension(APP_STATE.openEpubPath)) {
    // Handle MOBI file: 重组临时 EPUB 后复用 Epub 封面生成。
    Mobi lastMobi(APP_STATE.openEpubPath, "/.aireader");
    if (!Storage.exists(lastMobi.getTempEpubPath().c_str())) {
      if (!lastMobi.load()) {
        LOG_ERR("SLP", "Failed to reassemble last MOBI");
        return (this->*renderNoCoverSleepScreen)();
      }
    }
    Epub lastEpub(lastMobi.getTempEpubPath(), "/.aireader");
    // [A+B fix 2026-09-14] Plan A: 借出帧缓冲 48KB 给重组临时 EPUB 的构建与封面解压
    // (封面图走 streaming inflate, 需 32KB 滑窗)。与 EPUB 分支同因同策。
    {
      GfxRenderer::FrameBufferLoan loan(renderer);
      if (!lastEpub.load(true)) {
        LOG_ERR("SLP", "Failed to load last mobi epub");
        return (this->*renderNoCoverSleepScreen)();
      }
      if (!lastEpub.generateCoverBmp(cropped)) {
        LOG_ERR("SLP", "Failed to generate mobi cover bmp");
        return (this->*renderNoCoverSleepScreen)();
      }
    }
    coverBmpPath = lastEpub.getCoverBmpPath(cropped);
  } else if (FsHelpers::hasPdfExtension(APP_STATE.openEpubPath)) {
    // Handle PDF: 没有内嵌封面, 用"已渲染过的第 0 页"当封面。
    //   注意 generateCoverBmp() 只是检查第 0 页缓存是否存在 —— 这里不渲染任何页面,
    //   因为关机流程不给几百毫秒级的整页解码时间。没打开过就走无封面分支。
    Pdf lastPdf(APP_STATE.openEpubPath, "/.aireader");
    if (!lastPdf.load()) {
      LOG_ERR("SLP", "Failed to load last PDF");
      return (this->*renderNoCoverSleepScreen)();
    }
    if (!lastPdf.generateCoverBmp()) {
      LOG_DBG("SLP", "PDF page 0 not rendered yet, no cover");
      return (this->*renderNoCoverSleepScreen)();
    }
    coverBmpPath = lastPdf.getCoverBmpPath();
  } else {
    return (this->*renderNoCoverSleepScreen)();
  }

  HalFile file;
  if (Storage.openFileForRead("SLP", coverBmpPath, file)) {
    Bitmap bitmap(file);
    if (bitmap.parseHeaders() == BmpReaderError::Ok) {
      LOG_DBG("SLP", "Rendering sleep cover: %s", coverBmpPath.c_str());
      renderBitmapSleepScreen(bitmap);
      return;
    }
  }

  return (this->*renderNoCoverSleepScreen)();
}

void SleepActivity::renderLastScreenSleepScreen() const {
  const auto pageHeight = renderer.getScreenHeight();
  renderer.drawImage(MoonIcon, 0, pageHeight - MOONICON_HEIGHT, MOONICON_WIDTH, MOONICON_HEIGHT);
  if (gpio.deviceIsX3()) {
    // The controller still holds the displayed page, so its differential base
    // waveform can add the moon without a full-screen flash.
    renderer.displayGrayscaleBase(HalDisplay::FAST_REFRESH);
  } else {
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
  }
}

void SleepActivity::renderBlankSleepScreen() const {
  renderer.clearScreen();
  renderer.displayBuffer(HalDisplay::HALF_REFRESH);
}

// =====================================================================
// Power-off 专属渲染(关机画面, 由 enterDeepSleep(forPowerOff=true) 触发)
// =====================================================================

void SleepActivity::renderPowerOffScreen() const {
  // 【作用】按设置里的 Power Off Screen 选项(SETTINGS.powerOffScreen, 启动时已从 NVS 载入)决定关机画面:
  //         Default(0)        -> 显示内置默认封面位图(552x768 1bpp, src/images/DefaultPowerOffCover.h);
  //                              [2026-08-29 修订] 之前是"整屏涂黑", 现改为显示 defaultcover.png, 不再保留旧"全黑"行为。
  //         AI-Reader Logo(1) -> 显示内置 logo120(src/images/Logo120.png 预格式化位图);
  //         Custom(2)         -> 优先显示 NVS 记录的壁纸(用户在文件浏览器里选的那张), 没记录或文件失效
  //                              则显示 /Cloud/Image/ 下首张图片(png/jpg/jpeg); 都没有则黑屏。
  //         【方向约定】关机画面跟随系统 Read Ori(SETTINGS.orientation):
  //         Default 内置封面(drawCoverFullScreen)与 AI-Reader Logo(drawLogoScaled) 均为逐像素绘制、
  //         内部走 rotateCoordinates(方向感知), 故 Read Ori=Portrait 180 时整屏(含 Logo 与副标题)会 180° 翻转;
  //         自定义壁纸经 CoverImage/ Bitmap 直写, 同样按当前方向呈现。
  //         [2026-10-16] 不再强制 Portrait: 原强制是为规避 drawImage 不旋转位图导致的 Logo 反向(见上方分支注释),
  //         现已让 GfxRenderer::drawImage 在 PortraitInverted 下改走逐像素 drawPixel 路径(同 drawBitmap),
  //         即可直接跟随系统方向, 无需强制; 且启动流程已按 SETTINGS.orientation 设定 renderer 方向, 不会继承
  //         前序 Activity 的异常方向。
  // 【入参】无(const 方法, 只读 SETTINGS 与文件系统)。
  // 【返回值】无。
  LOG_DBG("SLEEP","powerOffScreen:%d",SETTINGS.powerOffScreen);
  switch (SETTINGS.powerOffScreen) {
    case (CrossPointSettings::POWER_OFF_SCREEN::POWER_OFF_AI_LOGO):
      renderAiLogoPowerOff();
      return;
    case (CrossPointSettings::POWER_OFF_SCREEN::POWER_OFF_CUSTOM): {
      // 自定义: 优先用【文件浏览器里指定的那张图】(路径存 NVS), 没有记录/文件失效才回退到
      // /Cloud/Image/ 目录首张图(字典序最小的 png/jpg/jpeg; 壁纸/封面/屏保混放, 取首张)。两者都无则黑屏。
      if (renderPowerOffWallpaper()) return;
      const std::string wallpaper = findFirstImageInDir(kPowerOffWallpaperDir);
      if (wallpaper.empty()) {
        LOG_INF("SLP", "power off custom: no image under %s, fallback to black", kPowerOffWallpaperDir);
      } else if (renderImageFileSleepScreenWithFallback(wallpaper)) {
        return;  // 已按图片默认方向居中上屏(CoverImage 直写, PNG 堆不足时自动降级低堆兜底)
      }
      renderDefaultPowerOff();  // 目录空 / 解码失败 -> 显示内置默认封面(不再黑屏, 仍有一张图)
      return;
    }
    default:  // POWER_OFF_DEFAULT
      renderDefaultPowerOff();
      return;
  }
}

// 【作用】Custom 模式下渲染"用户在文件浏览器里指定的关机壁纸"。
//         路径来自 NVS(poffwp 键, 由 FileBrowserActivity 的「Set Power-off Wallpaper」菜单项写入)。
//         按扩展名分流到两条解码路径:
//           .bmp          -> Bitmap 解析 + renderBitmapSleepScreen(支持缩放/裁剪/灰度)
//           .png/.jpg/.jpe-> renderImageFileSleepScreenWithFallback: CoverImage 直写帧缓冲优先,
//                            PNG 在堆不足(~47KB PNGdec 解码器放不下)时自动降级低堆转换兜底
//         两路都不通(无记录 / 文件被删 / 解码失败)时返回 false, 交由调用方回退。
// 【入参】无(const 方法; 只读 NVS 与文件系统)。
// 【返回值】bool —— true=已成功显示壁纸(已上屏); false=未显示(调用方需回退)。
bool SleepActivity::renderPowerOffWallpaper() const {
  // 作用: NvsStore::instance().getPowerOffWallpaperPath(out) -> bool, 从 NVS 读已保存的壁纸绝对路径;
  //       无记录返回 false(用户还没设过, 或设过又被清掉)。
  std::string path;
  if (!NvsStore::instance().getPowerOffWallpaperPath(path)) {
    LOG_DBG("SLP", "power off custom: no wallpaper path in NVS, try dir scan");
    return false;
  }

  // --- BMP 分支: 走 Bitmap 解析(与 renderCustomSleepScreen 里读 /sleep.bmp 同款) ---
  if (FsHelpers::hasBmpExtension(path)) {
    HalFile file;
    // 作用: Storage.openFileForRead(tag, path, file) -> bool, 只读方式打开文件; 失败返回 false(文件被删/卡未挂载)。
    if (!Storage.openFileForRead("SLP", path.c_str(), file)) {
      LOG_ERR("SLP", "power off wallpaper (.bmp) missing: %s", path.c_str());
      return false;
    }
    Bitmap bitmap(file, true);
    if (bitmap.parseHeaders() != BmpReaderError::Ok) {
      LOG_ERR("SLP", "power off wallpaper (.bmp) parse failed: %s", path.c_str());
      file.close();
      return false;
    }
    LOG_INF("SLP", "power off wallpaper (bmp): %s", path.c_str());
    renderBitmapSleepScreen(bitmap);
    file.close();
    return true;
  }

  // --- PNG / JPEG 分支: 先 CoverImage 直写, PNG 堆不足(~47KB 解码器放不下)时降级低堆转换兜底 ---
  // 作用: renderImageFileSleepScreenWithFallback(path) -> bool, 两级降级渲染, 成功即已上屏。
  if (renderImageFileSleepScreenWithFallback(path)) {
    LOG_INF("SLP", "power off wallpaper (image): %s", path.c_str());
    return true;
  }
  LOG_ERR("SLP", "power off wallpaper decode failed: %s", path.c_str());
  return false;
}

void SleepActivity::renderAiLogoPowerOff() const {
  // 【作用】关机画面=AI-Reader Logo: 与 BootActivity 开机 Logo 视觉完全一致 ——
  //        Logo120 经 drawLogoScaled 逐像素放大到 192px 居中绘制(实心填充、黑色饱和、90° CCW 预编码
  //        方阵正立), 下方显示 "AI-Reader" 副标题; 版本号仅在设置界面显示, 此处不再绘制。
  //        [2026-08-14] 去掉了原先"优先读 SD 上 /cloud/logo.png"的分支——该分支会让卡上残留的
  //        logo.png 抢占显示, 与"AI-Reader Logo 就显示 logo120.png"的约定不符。
  //        renderPowerOffScreen() 已在本函数前统一置 Portrait 朝向(与 BootActivity 一致), 此处不再设置。
  // 【入参】无。
  // 【返回值】无。
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  // 作用: clearScreen()(无参=0xFF) 铺白底; drawLogoScaled 把 120 源放大到 kBootLogoSize(192) 居中。
  renderer.clearScreen();
  const int logoX = (screenW - kBootLogoSize) / 2;
  const int logoY = (screenH - kBootLogoSize) / 2;
  drawLogoScaled(renderer, Logo120, logoX, logoY, /*srcSize=*/120, /*dstSize=*/kBootLogoSize);
  // 副标题 "AI-Reader"(NOTOSERIF_14, 与 BootActivity 同字号同位置: pageHeight/2 + 115)。
  renderer.drawCenteredText(NOTOSERIF_14_FONT_ID, screenH / 2 + 115, "AI-Reader");
  // [2026-09-28] 版本号仅在设置界面显示, 关机画面不再绘制(与 BootActivity / BootLockActivity 一致)。
  // 作用: displayBuffer(HALF_REFRESH) 单程刷新上屏(不走 GC 多闪波形), 与其它休眠/关机画面一致。
  renderer.displayBuffer(HalDisplay::HALF_REFRESH);
}

// Default Cover 专用辅助(重新开一个匿名 namespace: 文件顶部那个已在 94 行关闭)
namespace {
// 【作用】把 1bpp MSB-first 位图按【逐像素】方式铺满全屏, 用于 DefaultPowerOffCover 这类
//         与逻辑视口同尺寸(552x768)的预设封面图。
//         【为何不用 drawImage】GfxRenderer::drawImage 是字节级 blit(见 GfxRenderer.cpp:1216),
//         它只旋转绘制原点而不旋转位图字节(源码里明确标着 `// TODO: Rotate bits`), 且原点会被
//         Portrait 分支再偏移一个 height, 全屏图走它会错位/越界。改用逐像素 drawPixel:
//         drawPixel 内部会调 rotateCoordinates() 把逻辑坐标正确映射到物理面板坐标, 无需我们
//         自己做旋转预编码, 位图数组可以直接按"PNG 原样"存放。
//         【内存】位图是 `static const uint8_t[]`, 编进固件 .rodata(flash), 不占 DRAM 运行时堆。
// 【入参】bitmap = 1bpp MSB-first 位图数组(bit 0 = 有墨/黑, bit 1 = 白, 行主序);
//        w/h = 位图逻辑宽高(应与 renderer.getScreenWidth/Height() 一致, 否则按屏幕尺寸裁剪)。
// 【返回值】无。
void drawCoverFullScreen(const GfxRenderer& renderer, const uint8_t bitmap[], const int w, const int h) {
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int drawW = std::min(w, screenW);  // 位图比屏幕大/小时都按屏幕边界裁剪, 防 drawPixel 越界报错
  const int drawH = std::min(h, screenH);
  const int rowBytes = (w + 7) / 8;  // 源位图每行字节数(552 -> 69)
  for (int y = 0; y < drawH; ++y) {
    const int rowBase = y * rowBytes;
    for (int x = 0; x < drawW; ++x) {
      // 作用: 取源位图第 y 行第 x 列的比特; MSB-first => 位序 = 7 - (x & 7)。
      const uint8_t byte = bitmap[rowBase + (x >> 3)];
      const bool ink = ((byte >> (7 - (x & 7))) & 1) == 0;  // bit 0 = 有墨
      // 作用: drawPixel(x, y, true) 在该逻辑坐标落一个黑点(state=true -> 清帧缓冲对应位)。
      //       只在有墨时调用: 无墨像素保持 clearScreen 铺好的白底, 省掉 40 万次冗余写。
      if (ink) renderer.drawPixel(x, y, true);
    }
    // 作用: resetTaskWatchdogIfSubscribed() —— 逐像素铺满 552x768(约 42 万次循环)耗时可能逼近
    //       TWDT 5s 窗口, 每铺完一行喂一次狗, 防看门狗 abort 重启。
    resetTaskWatchdogIfSubscribed();
  }
}
// 内置默认封面的逻辑尺寸与位图指针(须与所含 src/images/DefaultPowerOffCover*.h 的数组尺寸一致)。
//   [2026-10-23 分板型] 按设备宏选择: 3.98" 屏=552x768(DefaultPowerOffCover), 4.2" 屏=480x800
//   (DefaultPowerOffCover42); 数组本体在文件顶部 #if 处二选一编入, 此处只配对尺寸与指针。
//   [2026-10-28 E39P1_JLX] JLX 定制固件(env:e39p1_jlx)把"关机默认封面"也换成同一张 QR 说明图
//   (DefaultSleepCoverJLX, 552x768 1bpp)——与休眠画面统一, 用户要求关机默认壁纸=该 QR 图。
//   优先级: E39P1_PREVIEW_HOME > E39P1_JLX > 4.2" 板型 > 默认(3.98" 原封面)。JLX 仅存在于
//   e39p1(3.98")板型, 故尺寸取 552x768; Preview 同为 3.98" 板型(env:e39p1_preview), 尺寸 552x768。
#if defined(E39P1_PREVIEW_HOME)
constexpr int kDefaultCoverW = 552;
constexpr int kDefaultCoverH = 768;
constexpr const uint8_t* kDefaultCoverBitmap = DefaultPowerOffCoverPreview;
#elif defined(E39P1_JLX)
constexpr int kDefaultCoverW = 552;
constexpr int kDefaultCoverH = 768;
constexpr const uint8_t* kDefaultCoverBitmap = DefaultSleepCoverJLX;
#elif FREEINK_DEVICE_E39P1_42
constexpr int kDefaultCoverW = 480;
constexpr int kDefaultCoverH = 800;
constexpr const uint8_t* kDefaultCoverBitmap = DefaultPowerOffCover42;
#else
constexpr int kDefaultCoverW = 552;
constexpr int kDefaultCoverH = 768;
constexpr const uint8_t* kDefaultCoverBitmap = DefaultPowerOffCover;
#endif
}  // namespace

void SleepActivity::renderDefaultPowerOff() const {
  // 【作用】关机画面=Default: 显示内置默认封面位图。
  //        [2026-08-29 修订] 之前是"整屏涂黑", 现改为显示 defaultcover.png(用户提供的预设封面),
  //        让"什么也不设"的默认情况有一张像样的关机画面, 而不是全黑。
  //        [2026-10-23 分板型] 位图与尺寸按设备宏选择: 3.98" 屏用 DefaultPowerOffCover(552x768,
  //        源 3.98.png), 4.2" 屏用 DefaultPowerOffCover42(480x800, 源 4.5.png), 见顶部 #if 与
  //        kDefaultCoverBitmap 处注释。[2026-10-28 E39P1_JLX] JLX 定制固件在此分支优先用
  //        DefaultSleepCoverJLX(552x768 QR 说明图), 与休眠画面同一张。位图编在 flash(.rodata)里,
  //        不额外占用 ~300KB 的 DRAM 运行时堆。
  // 【入参】无(const 方法; 只读内置位图与 renderer)。
  // 【返回值】无。
  LOG_INF("SLP", "power off default cover: %dx%d bitmap", kDefaultCoverW, kDefaultCoverH);
  // 作用: clearScreen()(无参 = 0xFF) 铺白底; 之后只画墨点, 留白处保持白。
  renderer.clearScreen();
  // 作用: drawCoverFullScreen() 把内置封面逐像素铺满全屏(内部已喂看门狗), 见上方匿名 namespace。
  drawCoverFullScreen(renderer, kDefaultCoverBitmap, kDefaultCoverW, kDefaultCoverH);
  // 作用: displayBuffer(HALF_REFRESH) 单程刷新上屏(不走 GC 多闪波形), 与其它关机画面一致。
  renderer.displayBuffer(HalDisplay::HALF_REFRESH);
}

