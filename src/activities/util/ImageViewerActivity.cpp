#include "ImageViewerActivity.h"

#include <cmath>    // std::round: BMP 分支计算居中坐标(与 SleepActivity 同款)
#include <cstdio>   // snprintf: 解码失败时把错误码拼成用户可读的英文提示(见 buildFailureMessage)
#include <vector>   // std::vector<uint8_t>: CoverImage 直写模式占位空缓冲

#include <Bitmap.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>             // LOG_INF / LOG_ERR: 低堆降级路径的成败打点
#include <HalDisplay.h>          // 全局 display: releasePrevFrameBuffer()/ensurePrevFrameBuffer()/forceFullClearNext()/getPrevFrameBuffer()
#include <SilentRestart.h>       // silentRestart(): 低堆恢复失败兜底(软重启整理堆碎片, 跳过启动屏直进主页)
#include <esp_heap_caps.h>       // heap_caps_get_free_size / _largest_free_block: 解码前堆水位打点(诊断全白问题)
#include <PngToBmpConverter.h>  // PngToBmpConverter::pngFileTo1BitBmpStreamWithSize —— PNG 低堆降级转换(自实现 inflate)
#include <cstring>              // memcmp: PNG 签名与 IHDR 嗅探

#include "CrossPointSettings.h"
#include "NvsStore.h"             // NvsStore::instance().setPowerOffWallpaperPath() —— 写入 NVS(poffwp 键), 断电不丢
#include "components/UITheme.h"   // GUI.drawPopup / GUI.drawButtonHints —— 覆盖层弹窗与按钮提示
#include "fontIds.h"
#include "I18nKeys.h"
#include "util/CoverImage.h"      // CoverImage::decodeTo1bppFromFile() —— 直写帧缓冲解码(SleepActivity 同款)
#include "util/TaskWatchdog.h"    // resetTaskWatchdogIfSubscribed —— 长解码同步操作需喂狗

ImageViewerActivity::ImageViewerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string path)
    : Activity("ImageViewer", renderer, mappedInput), filePath(std::move(path)) {}

void ImageViewerActivity::onEnter() {
  Activity::onEnter();
#ifdef FLASH_SOFT_DU
  // [2026-11-10 黑基常开化·图像页豁免] 图像是大面积白底内容: 黑基差分(黑台账 vs 新帧)会把
  //   每一帧的【所有】白像素都判为变化(BW 组满强度白驱 ~19 帧), popup 叠加/多帧推屏体验崩溃
  //   —— 本页退出黑基, 回落 _prevFb 差分。必须在本页任何推屏(GUI.drawPopup/displayBuffer)
  //   与 ensure 之前调用: ① ensure 依赖黑基已关才真实分配 52KB(displayBuffer 入口自动 ensure
  //   时同样命中); ② 黑基开着时推屏会走黑基分支。onExit 统一重开(见下方)。
  display.setBlackBaseMode(false);
#endif
  screenW_ = renderer.getScreenWidth();
  screenH_ = renderer.getScreenHeight();
  needsDecode_ = true;   // 首帧由 render 触发内联解码(避免 onEnter 阻塞, 与 SleepActivity 等价)
  decodeOk_ = false;
  sizeTooLarge_ = false;  // [2026-10-19] 每次进入重置大小预检标记
  popupWasActive_ = false;
  // [2026-09-21 修复] 必须主动请求首帧渲染: 框架切换活动后【不会】自动渲染(ActivityManager::loop
  //   行 218-223 只认 requestedUpdate 标志, replaceActivity/onEnter 均不置位), 其它活动都在 onEnter
  //   里自己 requestUpdate(CalibreConnect:24 / BootPassword:19 / OpdsBookBrowser:60 同款)。
  //   本活动此前漏调 -> 从 Reader 重定向(FileBrowser 短按直开/云推送/CMD:IV)进入时 render task
  //   永不被唤醒 -> decodeInline 从未执行(日志无任何 [IV]) -> 屏幕停留在墨水屏残影上, 看似"渲染差"。
  //   旧交互(短按弹菜单)时菜单关闭恰有一次 requestUpdate 掩盖了此 bug, 09-20 短按直开改动后暴露。
  requestUpdate();
}

void ImageViewerActivity::onExit() {
#ifdef FLASH_SOFT_DU
  // [2026-11-10 黑基常开化] 退出图像豁免页: ① 先释放解码缓存(大块连续 DRAM 还给堆, 与原恢复块同序);
  //   ② 回收本会话按需分配的 _prevFb(52KB 回退休态); ③ 重新进入黑基 —— 下一页首帧走建立帧
  //   (0x10 写黑 + GC), 一次刷新同时重建黑基准 + 落新内容, 替代原"ensure 重建 _prevFb +
  //   forceFullClear 白底恢复"(黑基下 ensure 恒 true 不分配, 无失败即无 silentRestart 路径)。
  imageBitmapBuf_.reset();
  imageBitmapBufSize_ = 0;
  display.releasePrevFrameBuffer();
  display.setBlackBaseMode(true);
  prevFbReleased_ = false;
  prevFbReallocated_ = false;
#else
  // [2026-09-08] 恢复被临时释放的差分基准帧缓冲 _prevFb。
  //   解码期曾释放 _prevFb 给解码器腾连续 DRAM; 离开界面前统一 ensurePrevFrameBuffer() + forceFullClearNext(),
  //   保证下一界面不残留本页画面(重建的基准是全白, 必须强制一次 GC 全清才能与面板残留画面对齐)。
  //   若 ensure 失败(堆已碎片化) → silentRestart() 软重启整理碎片兜底(与 CloudBookDownloadActivity::onExit 一致)。
  if (prevFbReleased_ || prevFbReallocated_) {
    // [2026-10-23 修正] 反转优先级后, 解码期 52KB 图片缓存可能在离开界面时仍被持有(我们不再为恢复 _prevFb 而丢弃它)。
    //   但 ensurePrevFrameBuffer 需要 ~52KB 连续 DRAM; 若缓存仍占用则 ensure 失败 → 落到 silentRestart() 软重启(极差)。
    //   故离开界面前**先释放缓存**, 把 52KB 连续 DRAM 还给堆, 再 ensurePrevFrameBuffer 必成功重建差分基准。
    imageBitmapBuf_.reset();
    imageBitmapBufSize_ = 0;
    if (display.ensurePrevFrameBuffer()) {
      display.forceFullClearNext();
      LOG_INF("IV", "restored _prevFb on exit, forceFullClearNext armed");
    } else {
      // [2026-09-22 静默重启恢复"上一界面"] _prevFb 恢复失败 → 软重启整理堆碎片前, 先把"当前图片的
      //   SD 卡绝对路径"写入 NVS 续进记录(type=6 + 路径), 复用 main.cpp 的 reopenType==6 分支:
      //   重启后 goToFileBrowser(reopenPath) 打开文件浏览器并定位到本图所在目录(且选中本图),
      //   即"回到打开图片之前的那个界面 + 恢复其目录结构", 而非重开图片本身(用户 09-22 明确要求)。
      //   与 BmpViewerActivity::loop 的 Back 处理(activityManager.goToFileBrowser(filePath))完全同构——
      //   本页静默重启是"返回文件浏览器"的兜底路径; 正常返回(堆未碎片化)由 loop() 的 Back 处理
      //   (activityManager.goToFileBrowser(filePath)) 重建文件浏览器——因本活动是 replace 进来(父活动已销毁,
      //   活动栈为空), 仅靠弹栈会回 Home(见 "No more activities on stack, going home"), 故必须显式跳转。
      //   作用: NvsStore::instance().setReopenFile(6, filePath) -> void, 写 NVS(reopen_type/reopen_path 键),
      //        掉电不丢; 普通 silentRestart() 不写路径, 故必须【先写后重启】。
      LOG_ERR("IV", "failed to restore _prevFb on exit, silent restart (return to browser: %s)", filePath.c_str());
      // [2026-09-22] 软重启前弹"正在跳转"toast: 静默重启全程 ~2s 且期间屏幕保留旧画面, 先明示"正在切换"
      //   避免用户以为按键无响应/死机。作用: GUI.drawPopup(renderer, msg) —— 全 App 统一弹框样式(顶部
      //   居中小黑框), refresh 默认 true, 内部已 displayBuffer() 推屏, 无需再手动推。
      GUI.drawPopup(renderer, tr(STR_JUMPING));
      delay(1200);  // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏可见
      NvsStore::instance().setReopenFile(6, filePath);
      silentRestart();  // 硬复位前仍走软重启整理堆碎片, 不返回
      return;           // ESP.restart() 为硬复位, 此处仅防御性收尾
    }
    prevFbReleased_ = false;
    prevFbReallocated_ = false;
  }
#endif
  Activity::onExit();
  // [2026-11-10 黑基常开化] 黑基已重开(FLASH_SOFT_DU+e39p1 恒真; 未定义宏时恒 false) → 跳过
  //   白底过渡帧: 下一页建立帧直接 GC 落内容, 比原"clearScreen 白屏 HALF 一帧 → 下一页差分"少一次推屏。
  if (display.isBlackBaseMode()) return;
  renderer.clearScreen();
  renderer.displayBuffer(HalDisplay::HALF_REFRESH);
}

// ============================================================================
// [2026-10-19] 失败提示卡片(自动换行): 原 drawCenteredText 单行绘制, 英文长文案
//   ("Image too large to view, keep image size within 3MB")横向超出屏幕(用户要求改弹框+换行)。
//   [2026-10-19 二次改] 用户确认方案 B: 白底圆角卡 + 黑描边 + 顶部图片图标 + 均衡断行黑字。
//   GUI.drawPopup 不换行且是黑底 toast 风格, 故自绘(ivDrawFailureMessageBox)。
// ============================================================================

// 【作用】取 UTF-8 首字节的字符总字节数(续字拼接用, 保证 CJK 多字节字符不被截断)。
// 【入参】lead —— UTF-8 首字节。
// 【返回值】该字符占 1~4 字节。
static size_t ivUtf8CharLen(unsigned char lead) {
  if (lead < 0x80) return 1;
  if ((lead >> 5) == 0x6) return 2;
  if ((lead >> 4) == 0xE) return 3;
  return 4;
}

// 【作用】把提示文案按限宽贪心折成多行: 英文按空格分词整词折行; 单个"词"自身超宽时
//   (典型: 无空格的中文整句)逐 UTF-8 字符硬折。
// 【入参】renderer —— 测宽用; message —— 待折文案; maxW —— 单行最大像素宽。
// 【返回值】折行结果(每行一条, 顺序保持原文)。
static std::vector<std::string> ivGreedyWrap(const GfxRenderer& renderer, const char* message, int maxW) {
  const std::string text(message);
  std::vector<std::string> lines;
  if (text.empty() || maxW <= 0) return lines;
  auto widthOf = [&](const std::string& s) { return renderer.getTextWidth(UI_12_FONT_ID, s.c_str()); };

  // 按空格切词(连续空格丢弃); CJK 整句无空格 → 整句成为一个超宽"词", 走下方硬折。
  std::vector<std::string> tokens;
  for (size_t i = 0; i < text.size();) {
    while (i < text.size() && text[i] == ' ') ++i;
    size_t j = i;
    while (j < text.size() && text[j] != ' ') ++j;
    if (j > i) tokens.push_back(text.substr(i, j - i));
    i = j;
  }

  std::string cur;
  for (const auto& tok : tokens) {
    const std::string cand = cur.empty() ? tok : cur + " " + tok;
    if (widthOf(cand) <= maxW) {
      cur = cand;
      continue;
    }
    if (!cur.empty()) {
      lines.push_back(cur);
      cur.clear();
    }
    if (widthOf(tok) > maxW) {
      // 硬折: 逐 UTF-8 字符累加, 超宽即断行(中文整句走这里)
      for (size_t p = 0; p < tok.size();) {
        const size_t cl = ivUtf8CharLen(static_cast<unsigned char>(tok[p]));
        const std::string ch = tok.substr(p, cl);
        p += cl;
        if (!cur.empty() && widthOf(cur + ch) > maxW) {
          lines.push_back(cur);
          cur.clear();
        }
        cur += ch;
      }
    } else {
      cur = tok;
    }
  }
  if (!cur.empty()) lines.push_back(cur);
  return lines;
}

// 【作用】对外折行入口: 先贪心得到行数 n, 再二分找"能保持行数不变的最小限宽"重折一遍 ——
//   各行宽度尽量接近, 消除"第一行撑满、第二行孤零零两词"的不均衡观感(方案 B 视觉优化)。
// 【入参】同 ivGreedyWrap。
// 【返回值】均衡化后的折行结果。
static std::vector<std::string> ivWrapPopupLines(const GfxRenderer& renderer, const char* message, int maxW) {
  std::vector<std::string> lines = ivGreedyWrap(renderer, message, maxW);
  const size_t n = lines.size();
  if (n < 2) return lines;
  // 二分最小限宽 lo: ivGreedyWrap(lo) 行数 <= n。行数不变时用它 → 各行更均匀。
  int lo = 1, hi = maxW;
  while (lo < hi) {
    const int mid = lo + (hi - lo) / 2;
    if (ivGreedyWrap(renderer, message, mid).size() <= n) {
      hi = mid;
    } else {
      lo = mid + 1;
    }
  }
  std::vector<std::string> balanced = ivGreedyWrap(renderer, message, lo);
  if (balanced.size() == n) return balanced;  // 防御: 行数意外膨胀时退回贪心结果
  return lines;
}

// 【作用】绘制"图片"线性图标(圆角相框 + 山 + 太阳, 线稿风格), 居中于 (cx, cy)。
// 【入参】renderer —— 绘制目标; cx/cy —— 图标中心; s —— 半宽(总宽 2s); state —— true=黑色。
// 【返回值】无。
static void ivDrawImageIcon(GfxRenderer& renderer, int cx, int cy, int s, bool state) {
  const int x0 = cx - s, x1 = cx + s;
  const int y0 = cy - static_cast<int>(s * 0.78f), y1 = cy + static_cast<int>(s * 0.78f);
  // 相框: 圆角描边(线宽 2)
  renderer.drawRoundedRect(x0, y0, x1 - x0, y1 - y0, 2, 5, state);
  // 太阳: 右上角小实心圆 —— 用 fillRect 逐行扫描线填充(fillArc 是 GfxRenderer 的 private
  //   实现辅助, activity 层不可调用; fillRect(int,int,int,int,bool) 是公开 API, :246)。
  const int sunR = 4;
  const int sx = x0 + static_cast<int>((x1 - x0) * 0.72f), sy = y0 + static_cast<int>((y1 - y0) * 0.28f);
  for (int dy = -sunR; dy <= sunR; ++dy) {
    // 每行半宽 = sqrt(r^2 - dy^2), 填一条 1px 高的横线 → 拼成实心圆
    const int hw = static_cast<int>(sqrtf(static_cast<float>(sunR * sunR - dy * dy)));
    renderer.fillRect(sx - hw, sy + dy, hw * 2 + 1, 1, state);
  }
  // 山: 两段折线
  renderer.drawLine(x0 + 6, y1 - 6, cx - 3, cy + 3, 2, state);
  renderer.drawLine(cx - 3, cy + 3, x1 - 10, y1 - 6, 2, state);
}

// 【作用】屏幕中央绘制失败提示卡片(方案 B, 用户确认): 白底圆角卡 + 黑色描边 + 顶部"图片"图标
//   + 均衡换行的居中黑字。区别于 GUI.drawPopup 的黑底 toast —— 失败提示是"页面级信息", 浅色卡更清爽。
// 【入参】renderer —— 绘制目标; message —— 提示文案; screenW/screenH —— 屏幕尺寸(卡片居中用)。
// 【返回值】无(直接绘制, 不推屏 —— 由调用方统一推)。
static void ivDrawFailureMessageBox(GfxRenderer& renderer, const char* message, int screenW, int screenH) {
  // 卡片宽 74% 屏宽(收窄, 不再通栏); 上下内边距 18px; 图标区高 56px。
  const int boxW = static_cast<int>(screenW * 0.74f);
  const int kMarginY = 18;
  const int kIconAreaH = 56;
  const int kRadius = 18;
  const int maxTextW = boxW - 2 * kMarginY;
  const std::vector<std::string> lines = ivWrapPopupLines(renderer, message, maxTextW);
  if (lines.empty()) return;
  const int lineH = renderer.getLineHeight(UI_12_FONT_ID);
  const int boxH = kIconAreaH + static_cast<int>(lines.size()) * lineH + 2 * kMarginY;
  const int boxX = (screenW - boxW) / 2;
  const int boxY = (screenH - boxH) / 2;

  // 黑色外描边(3px) + 白色卡面(用户选定的方案 B)
  renderer.drawRoundedRect(boxX - 3, boxY - 3, boxW + 6, boxH + 6, 3, kRadius + 3, true);
  renderer.fillRoundedRect(boxX, boxY, boxW, boxH, kRadius, Color::White);

  // 顶部图标(黑色线稿, 居中)
  ivDrawImageIcon(renderer, screenW / 2, boxY + kIconAreaH / 2, 22, true);

  // 文案: 每行水平居中, 黑字(drawText 默认 ink=true)
  int y = boxY + kIconAreaH + kMarginY;
  for (const auto& l : lines) {
    const int tw = renderer.getTextWidth(UI_12_FONT_ID, l.c_str());
    const int tx = boxX + (boxW - tw) / 2;
    renderer.drawText(UI_12_FONT_ID, tx, y, l.c_str());
    y += lineH;
  }
}

void ImageViewerActivity::decodeInline() {
  // [DIAG 2026-09-07] 解码前堆水位: 无 PSRAM 板若 largest 不够解码器(~17.5KB JPEG)会直接放弃返回白屏。
  LOG_INF("IV", "[DIAG] decodeInline start: free=%u largest=%u path=%s",
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), filePath.c_str());
  // 首次进入 / 弹窗关闭后恢复底图时的"完整"路径:
  //   1. 清白 + 画 "Decoding..." 占位 + 推一次(用户立刻看到提示)
  //   2. 调 decodeAndPlot() 核心解码 + 同步写 framebuffer + 缓存 imageBitmap_
  //   3. 推屏(成功: 半刷上 image; 失败: 清白 + 失败提示)
  // 与 SleepActivity::renderImageFileSleepScreen / renderBitmapSleepScreen 流程一致。
  renderer.clearScreen();
  renderer.drawCenteredText(NOTOSANS_14_FONT_ID, screenH_ / 2, tr(STR_DECODING));
  renderer.displayBuffer(frameRefreshMode());  // [2026-11-12] 黑基兜底会话 → FAST(黑台账差分), 常态 → HALF

  decodeAndPlot();
  ensurePrevFbAfterDecode();   // [2026-09-22 修复] 解码后重建 _prevFb, 失败则弃缓存, 杜绝偶发全刷

  // [DIAG 2026-09-07] decodeAndPlot 后: decodeOk_=true 但屏白 => 看上面的 [DIAG] decodeAndPlot 行 ink 计数。
  LOG_INF("IV", "[DIAG] after decodeAndPlot: decodeOk_=%d", (int)decodeOk_);
  if (decodeOk_) {
    renderer.displayBuffer(frameRefreshMode());  // 半刷上屏(与 Sleep 同款, 不黑闪); 黑基兜底会话转 FAST 差分 [2026-11-12]
  } else {
    // 解码失败: 堆不足 / 非 PNG·JPEG·BMP / 文件损坏 -> 统一"不支持展示"提示 + 退回按钮提示。
    //   [2026-10-19] 屏显文案统一为 STR_UNSUPPORTED_IMAGE(用户要求, 全语言覆盖);
    //   具体根因(failMsg_, 按格式的解码库错误码)仅在串口日志透出, 便于排查。
    LOG_INF("IV", "decode failed root cause: %s", failMsg_);
    renderer.clearScreen();
    // [2026-10-19] >3MB 预检命中显示"图片太大，不支持查看", 其余失败显示"不支持展示"。
    //   [2026-10-19 二次改] 单行 drawCenteredText 横向超屏(英文长文案), 改为自动换行弹框(用户要求)。
    ivDrawFailureMessageBox(renderer, sizeTooLarge_ ? tr(STR_IMAGE_TOO_LARGE) : tr(STR_UNSUPPORTED_IMAGE),
                            screenW_, screenH_);
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer(frameRefreshMode());
  }
}

// ============================================================================
// PNG 尺寸嗅探（仅读 IHDR，~33 字节，不分配大块内存）
// ============================================================================
// 【作用】从 SD 文件读取 PNG IHDR chunk 提取宽高，用于解码前判断是否需要走降级路径。
//       读取量极小（签名 8B + 长度 4B + "IHDR" 4B + 宽 4B + 高 4B + 其余 5B + CRC 4B = 33B），
//       不会触发堆分配，可在解码前安全调用。
// 【入参】path —— PNG 文件绝对路径；outW/outH —— [输出] 图片像素宽高（IHDR 原始值）。
// 【返回值】true=成功读取到合法 PNG 的 IHDR（outW/outH 有效）；
//          false=非 PNG / 文件无法打开 / IHDR 缺失 / 读取失败（outW/outH 保持 0）。
static bool peekPngDimensions(const char* path, uint32_t& outW, uint32_t& outH) {
  outW = outH = 0;
  // 作用: Storage.openFileForRead("IV", path, file) -> bool, 只读打开; 失败返回 false。
  HalFile file;
  if (!Storage.openFileForRead("IV", path, file)) return false;

  // PNG 签名: 89 50 4E 47 0D 0A 1A 0A (8 字节, 固定)
  static const uint8_t kPngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  uint8_t sig[8];
  if (file.read(sig, 8) != 8 || memcmp(sig, kPngSig, 8) != 0) { file.close(); return false; }

  // IHDR chunk: [length:4BE][type:"IHDR":4][width:4BE][height:4BE][rest:5][CRC:4]
  uint8_t buf[4];
  // 跳过 length 字段(我们不需要验证它一定是 13, 解码器会做)
  if (file.read(buf, 4) != 4) { file.close(); return false; }
  // 验证 chunk type == "IHDR"
  if (file.read(buf, 4) != 4 || memcmp(buf, "IHDR", 4) != 0) { file.close(); return false; }
  // 读 width (big-endian uint32)
  auto readBE32 = [&file](uint8_t* b) -> bool {
    return file.read(b, 4) == 4;
  };
  uint8_t w[4], h[4];
  if (!readBE32(w) || !readBE32(h)) { file.close(); return false; }
  outW = (static_cast<uint32_t>(w[0]) << 24) | (static_cast<uint32_t>(w[1]) << 16) |
         (static_cast<uint32_t>(w[2]) << 8)  | static_cast<uint32_t>(w[3]);
  outH = (static_cast<uint32_t>(h[0]) << 24) | (static_cast<uint32_t>(h[1]) << 16) |
         (static_cast<uint32_t>(h[2]) << 8)  | static_cast<uint32_t>(h[3]);

  file.close();
  return (outW > 0 && outH > 0);
}

// [2026-10-19] 查看图片大小上限: 文件 >3MB 打开预览时直接提示"图片太大，不支持查看"(用户要求),
//   不进解码流程(解码前就拦下, 零解码窗口/零内存压力)。阈值 3 MiB = 3*1024*1024 字节。
//   注意: 必须定义在 decodeAndPlot() 之前 —— static constexpr 遵守先声明后使用,
//   曾因放在下方 showWallpaperPopup 附近导致 :177 使用点报 "was not declared in this scope"。
static constexpr uint64_t kMaxViewImageBytes = 3ULL * 1024 * 1024;

void ImageViewerActivity::decodeAndPlot() {
  // 解码 + 直写帧缓冲 + 同步缓存 1bpp(用于 popup 期间快速重画底图)。
  // 不清屏不推屏不画占位 — 由调用方(decodeInline 或 popup 分支)负责。

  // [2026-10-19] 文件大小预检(用户要求): >3MB 直接判"图片太大"，不进解码流程。
  //   放在最顶部 → 此时 _prevFb 尚未释放、解码器/缓存均未分配, 零内存压力零解码窗口。
  //   命中后置 sizeTooLarge_=true(失败屏显据此选"图片太大"专属文案), 由调用方的失败分支显示。
  //   作用: Storage.openFileForRead(tag, path, f) -> bool + f.fileSize64() -> uint64_t 取字节数。
  {
    uint64_t fileSz = 0;
    HalFile f;
    if (Storage.openFileForRead("IV", filePath.c_str(), f)) {
      fileSz = f.fileSize64();
      f.close();
    }
    if (fileSz > kMaxViewImageBytes) {
      sizeTooLarge_ = true;
      decodeOk_ = false;
      LOG_INF("IV", "file too large to view (%llu bytes > 3MB): %s",
              (unsigned long long)fileSz, filePath.c_str());
      return;
    }
    sizeTooLarge_ = false;
  }

  // [2026-09-08] 解码是重内存操作(解码器 ~17.5KB JPEG / ~47KB PNG + 下方 52KB 1bpp 缓存),
  //   在分配前先释放差分基准帧缓冲 _prevFb(~52KB 连续 DRAM), 给解码器/缓存腾空间,
  //   避免无 PSRAM 板(largest 不够)解码失败白屏。参考 CloudBookDownloadActivity 的释放范式。
  //   释放后直到本函数返回都没有 displayBuffer 调用 → _prevFb 在整个解码窗口保持释放态;
  //   调用方(decodeInline / popup render)随后的 displayBuffer 会自动 ensure 重建 _prevFb(全白), 无需手动恢复。
  if (!prevFbReleased_) {
    display.releasePrevFrameBuffer();
    prevFbReleased_ = true;
    LOG_INF("IV", "released _prevFb before decode: freed ~52KB DRAM for decoder/cache");
  } else if (display.getPrevFrameBuffer() != nullptr) {
    // 防御: 上一轮残留已重建(如 popup 重解码), 再次释放维持窗口。
    display.releasePrevFrameBuffer();
    prevFbReallocated_ = true;
  }

  imageBitmapBuf_.reset();            // 重新解码前清空旧缓存
  imageBitmapBufSize_ = 0;
  imageOutW_ = imageOutH_ = 0;
  imageOffsetX_ = imageOffsetY_ = 0;

  const int screenW = screenW_, screenH = screenH_;

  // --- BMP 分支: 与 SleepActivity::renderBitmapSleepScreen 同款(Bitmap + drawBitmap 缩放/裁剪) ---
  if (FsHelpers::hasBmpExtension(filePath)) {
    HalFile file;
    // 作用: Storage.openFileForRead(tag, path, file) -> bool, 只读打开; 失败返回 false(文件被删/卡未挂载)。
    if (!Storage.openFileForRead("IV", filePath.c_str(), file)) {
      buildFailureMessage();  // 透出根因(BMP 只能报"损坏或不支持")
      decodeOk_ = false;
      return;
    }
    Bitmap bitmap(file, true);
    // 作用: bitmap.parseHeaders() -> BmpReaderError, 校验 BMP 头并取宽高; 非 Ok 即坏文件。
    if (bitmap.parseHeaders() != BmpReaderError::Ok) {
      file.close();
      buildFailureMessage();
      decodeOk_ = false;
      return;
    }
    // 缩放/裁剪几何 [2026-09-20] 改为 cover 满屏: 图片比屏幕大时按屏幕宽高比居中裁掉超出部分、
    // 缩小铺满全屏(不留白边、不拉伸变形); 裁完仍不足屏幕的小图不放大, 退回原 contain 居中。
    int x, y;
    float cropX = 0.0f, cropY = 0.0f;
    const auto pageWidth = screenW, pageHeight = screenH;
    const float ratio = static_cast<float>(bitmap.getWidth()) / static_cast<float>(bitmap.getHeight());
    const float screenRatio = static_cast<float>(pageWidth) / static_cast<float>(pageHeight);
    // 裁剪窗口 = 与屏幕同比例的最大内接窗口(居中); cropX/cropY 是 drawBitmap 语义的
    // "两侧合计裁剪占比"(内部 cropPix = dim * crop / 2, 从两边对称裁)。
    if (ratio > screenRatio) {
      cropX = 1.0f - screenRatio / ratio;   // 图偏宽: 裁左右
    } else {
      cropY = 1.0f - ratio / screenRatio;   // 图偏高: 裁上下
    }
    const float croppedW = (1.0f - cropX) * static_cast<float>(bitmap.getWidth());
    const float croppedH = (1.0f - cropY) * static_cast<float>(bitmap.getHeight());
    if (croppedW >= static_cast<float>(pageWidth) && croppedH >= static_cast<float>(pageHeight)) {
      x = 0;  // 裁剪窗口仍 >= 屏幕: drawBitmap 按屏盒等比缩小 -> 恰好满屏
      y = 0;
    } else {
      cropX = 0.0f;  // 小图: 不裁不放大的意义, 退回 1:1 居中
      cropY = 0.0f;
      x = (pageWidth - bitmap.getWidth()) / 2;
      y = (pageHeight - bitmap.getHeight()) / 2;
    }
    // 作用: renderer.drawBitmap(bitmap, x, y, pageW, pageH, cropX, cropY) —— 居中裁剪 + 等比缩小
    //       绘制位图, 内部逐行喂狗; 裁剪后窗口与屏幕同比例, 缩放后恰好铺满。
    renderer.drawBitmap(bitmap, x, y, pageWidth, pageHeight, cropX, cropY);
    resetTaskWatchdogIfSubscribed();  // 兜底超宽图单行抖动(与 Sleep 同款)
    file.close();
    // BMP 分支不写 imageBitmap_(走 Bitmap::drawBitmap 直写, 转 1bpp 缓存成本太高), 弹 popup 时会重新解析 BMP(慢但少见)。
    imageOutW_ = bitmap.getWidth();
    imageOutH_ = bitmap.getHeight();
    imageOffsetX_ = x;
    imageOffsetY_ = y;
    decodeOk_ = true;
    return;
  }

  // --- PNG / JPEG 分支: 与 SleepActivity::renderImageFileSleepScreen 同款 + 同步缓存 1bpp ---
  // [2026-09-07] PNG 大图预检：在分配 51KB 缓存和调用 decodeTo1bppFromFile（内部 new PNG() ~47KB）之前，
  //   先偷读 IHDR 拿原始尺寸。若图片明显大于屏幕或堆余量紧张，直接走 PngToBmpConverter 降级路径
  //   （自实现 inflate，不依赖 47KB PNGdec 对象，且内置按屏幕尺寸降分辨率）。
  //   这避免了"先 OOM 报错 → 再 fallback 重试"的两阶段浪费，大图一次命中正确路径。
  if (FsHelpers::hasPngExtension(filePath)) {
    uint32_t pngW = 0, pngH = 0;
    const bool peekOk = peekPngDimensions(filePath.c_str(), pngW, pngH);
    // 判定是否需要跳过 PNGdec 走降级：
    //   A) 嗅探失败(可疑文件) → 仍让主路径尝试, 它会给出准确错误码；
    //   B) 图片像素数超过屏幕 4 倍（说明需要大幅缩放才能显示，PNGdec 解全尺寸纯属浪费堆）；
    //   C) 堆最大连续块 < 60KB（PNGdec 47KB + 行缓冲 + 边际，在碎片化堆上必失败）。
    const uint64_t pngPx = static_cast<uint64_t>(pngW) * pngH;
    const uint64_t screenPx = static_cast<uint64_t>(screenW) * screenH;
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    constexpr size_t kPngDecMinHeap = 60 * 1024;  // PNGdec 安全下限(~47KB 解码器 + 行缓冲 + 边际)
    if (peekOk && (pngPx > screenPx * 4 || largest < kPngDecMinHeap)) {
      LOG_INF("IV", "PNG large (%ux%u, %llu px, heap largest=%u) -> low-heap fallback",
              (unsigned)pngW, (unsigned)pngH, (unsigned long long)pngPx, (unsigned)largest);
      // rawBmp 尚未分配(在下方), 无需释放; 直接走降级路径(内部自行管理内存)
      decodeOk_ = decodePngLowHeapFallback();
      return;           // 降级路径内部已设置 imageOutW/H/Offset + 推屏
    }
  }

  // 1bpp 缓存: 最多 screenW*screenH/8 = 52992B = 51.75KB。用 new(std::nothrow) 分配, 失败时降级到"无缓存"模式
  //   (弹 popup 期间会重新解码, 慢但正确)。-fno-exceptions 下不能 try/catch, nothrow 是唯一安全路径。
  const size_t maxBmpSize = static_cast<size_t>(screenW) * screenH / 8;
  uint8_t* rawBmp = new (std::nothrow) uint8_t[maxBmpSize];
  const bool haveCache = (rawBmp != nullptr);
  if (haveCache) {
    memset(rawBmp, 0xFF, maxBmpSize);  // 默认全白（与 CoverImage::produceOutput 一致: bit=1=白）
  }

  int outW = 0, outH = 0;
  uint32_t pxCounter = 0;
  // [DIAG 2026-09-07] 真正写进帧缓冲的黑点计数: 这是"图像到底有没有进帧缓冲"的决定性证据。
  //   plottedInk==0 而解码 ok=true -> 解码/落点层根本没画黑点(全白根因在此);
  //   plottedInk 很大但屏仍白 -> 帧缓冲有图、问题在推屏/面板层(看 driver 的 [REFRESH] 日志)。
  uint32_t plottedTotal = 0, plottedInk = 0;
  // 作用: plot(ox, oy, ink) —— 解码库每解出一个墨点回调一次(ox/oy 已是【输出图】坐标, 旋转/反转已应用)。
  //       居中后直接 drawPixel 直写帧缓冲; 同时同步写 rawBmp(若有): bit=0=黑, bit=1=白, packed。
  //       每 1024 像素喂一次 TWDT: 全屏高分辨率图解码可能 >5s 且不主动让出, 期间若当前任务已订阅看门狗
  //       会被 panic 重启(与 Sleep 同款防护)。
  auto plot = [&](int ox, int oy, bool ink) {
    const int dx = (screenW - outW) / 2;  // 居中: 实际解码尺寸(≤全屏盒子)在屏中央
    const int dy = (screenH - outH) / 2;
    // [2026-09-27 修复] 越界护栏: coverFit 铺满时输出图 fh 可能 > 屏幕高(本例 781>768), 超界行本应
    //   裁剪丢弃; 若直接写 rawBmp(按 screenW*screenH/8 分配)会越界写坏相邻堆 -> CORRUPT HEAP
    //   (got 0xffffffff) -> assert -> 重启。故超界坐标既不落帧缓冲也不写 rawBmp。
    //   此路径独立于 JPEG 损坏(见 CoverImage 的 COMPAT 补丁), 任何"竖图 coverFit"都会触发,
    //   之前因解码器先于此处崩而被掩盖。
    const bool inBounds = (ox >= 0 && ox < screenW && oy >= 0 && oy < screenH);
    if (inBounds) {
      renderer.drawPixel(dx + ox, dy + oy, ink);
    }
    ++plottedTotal;
    if (ink) ++plottedInk;  // 仅统计黑(墨)点
    if (haveCache && inBounds) {
      // 1bpp packed, MSB-first: (oy * outW + ox) / 8 字节, bit 位置 = 7 - (ox & 7)
      const size_t byteIdx = (static_cast<size_t>(oy) * outW + ox) >> 3;
      const uint8_t bitMask = static_cast<uint8_t>(0x80u >> (ox & 7));
      // [2026-09-27] 双护栏: 即便坐标越界也绝不写穿 rawBmp(maxBmpSize = screenW*screenH/8)
      if (byteIdx < maxBmpSize) {
        if (ink) rawBmp[byteIdx] &= static_cast<uint8_t>(~bitMask);  // 黑 = bit 0
        else     rawBmp[byteIdx] |= bitMask;                          // 白 = bit 1
      }
    }
    if ((++pxCounter & 0x3FF) == 0) resetTaskWatchdogIfSubscribed();
  };

  // 作用: CoverImage::decodeTo1bppFromFile(path, maxW, maxH, rotate90CCW=false, invert=false, outBmp, outW, outH, plot, gammaLut, halftoneDither)
  //       —— 按 magic 嗅探 PNG/JPEG, 解码回调逐像素直写帧缓冲。直写仅 ~17.5KB(JPEG)/~47KB(PNG)解码器对象,
  //       不分配 52KB tmp + 52KB outBmp, 故无 worker 16KB 栈占用时堆余量足够解全屏图。
  //       gammaLut 传入 getPhotoToneLut(): [2026-09-17 v3] 强色阶裁剪(<=50 纯黑 / >=200 纯白 /
  //       中间拉伸+轻度加深), 让绝大多数像素落在两端、仅窄过渡带参与抖动, 见 CoverImage.cpp。
  //       halftoneDither=false: 回到 FS 误差扩散 —— 实机验证聚集网点规律网格太显眼(v2 失败);
  //       配合色阶裁剪后亮/暗部已被裁成纯白/纯黑, FS 只在窄带内工作, 无满屏网纹、远看平滑
  //       (对齐真机预期效果: 强双峰直方图, 亮部 98% 干净)。
  std::vector<uint8_t> dummy;  // 直写模式不写 outBmp(像素已通过 plot 回调给我们)
  // coverFit=true: [2026-09-20] 收到照片不满屏时居中裁剪铺满全屏(用户要求); outW/H 恒等于全屏,
  //   plot 里 dx/dy 计算结果为 0, 居中偏移逻辑天然兼容。
  const bool ok = CoverImage::decodeTo1bppFromFile(filePath, screenW, screenH,
                                                   /*rotate90CCW=*/false, /*invert=*/false, dummy, outW, outH, plot,
                                                   /*gammaLut=*/CoverImage::getPhotoToneLut(),
                                                   /*halftoneDither=*/false,
                                                   /*coverFit=*/true);
  // [DIAG 2026-09-07] 解码结果全景: ok=是否解码成功; outW/H=输出尺寸; plottedTotal=回调总像素;
  //   plottedInk=其中黑(墨)点数。plottedInk==0 且 ok==true => 解码声称成功但帧缓冲全白(全白 bug 落点在此)。
  LOG_INF("IV", "[DIAG] decodeAndPlot: ok=%d outW=%d outH=%d plotted=%u ink=%u screen=%dx%d path=%s",
          (int)ok, outW, outH, plottedTotal, plottedInk, screenW, screenH, filePath.c_str());
  if (ok) {
    imageOutW_ = outW;
    imageOutH_ = outH;
    imageOffsetX_ = (screenW - outW) / 2;
    imageOffsetY_ = (screenH - outH) / 2;
    if (haveCache) {
      // 接管所有权: unique_ptr<uint8_t[]> 直接持有 raw buffer, 无需 memcpy
      imageBitmapBuf_ = std::unique_ptr<uint8_t[]>(rawBmp);
      imageBitmapBufSize_ = maxBmpSize;
    } else {
      delete[] rawBmp;  // 缓存失败, 释放
    }
    decodeOk_ = true;
  } else {
    // 【顺序铁律: 先释放 rawBmp, 再降级】rawBmp 是全屏 1bpp 缓存(3.98"=52992B / 4.2"=48000B),
    //   它本身就可能与 PNGdec 解码器对象(~47KB)抢连续 DRAM —— 换言之, PNG 解码之所以失败
    //   很可能正是这块缓存占走了空间。故必须在调 decodePngLowHeapFallback() 【之前】释放,
    //   把堆还给降级管线。若顺序颠倒(先降级后释放), 降级同样拿不到足够内存, 必然失败。
    delete[] rawBmp;
    buildFailureMessage();  // 把 PNG/JPEG 解码库的错误码翻译成用户可读提示
    // [2026-09-07] 堆不足(PNG_MEM_ERROR)导致的 PNG 失败【可以救】: 改走 PngToBmpConverter
    //   低堆流式管线重试一次(不依赖 PNGdec 的 ~47KB 解码器对象), 救回来就正常显示。
    //   限定条件: ① 必须是 PNG(转换器只吃 PNG); ② 必须是堆不足 —— 文件损坏/格式不支持
    //   降级也没用, 只会白白多花十几秒做一次注定失败的转换。
    //   失败时保留 failMsg_(buildFailureMessage 已填好的具体原因)给用户看。
    if (FsHelpers::hasPngExtension(filePath) && CoverImage::lastPngErrorIsOutOfMemory()) {
      decodeOk_ = decodePngLowHeapFallback();
    } else {
      decodeOk_ = false;
    }
  }
}

void ImageViewerActivity::ensurePrevFbAfterDecode() {
  // [2026-10-23 修正 · 反转优先级] 原实现在 _prevFb 无法与 52KB 图片缓存共存时**丢弃缓存**来恢复 _prevFb,
  //   换取"差分式半刷(无黑闪)"。但在无 PSRAM 板(DRAM total=300.8KB, 解码后 free≈28.6KB / largest≈10.9KB)
  //   上 52KB 缓存 + 52KB _prevFb 根本无法同时驻留, 于是**每次解码后缓存必被丢弃** —— 后续任何重绘
  //   (弹框出现 / 弹框内上下选择 / 电池档位变化触发 re-render) 都因缓存缺失而重跑整个 decodeAndPlot
  //   (实测 ~4s 解码 + 880ms GC 全清), 表现为"弹框很慢才出来 / 选向下很慢 / 自己闪几下"(用户 10-23 反馈)。
  //   反转优先级: **优先保留 52KB 图片缓存**(它是"快速重绘"的资产 —— 重解码一次 ≈4s 远贵于一次全刷),
  //   _prevFb 无法共存时**不丢弃缓存**, 接受下一次 displayBuffer 退化为 baseless 全刷(仅一次 e-ink 闪)
  //   —— 单次全刷的代价 << 每次交互都 4s 重解码。displayBuffer 自身会在 _prevFb 为 null 时自动全刷,
  //   无需此处手动处理; 离开界面时 onExit 会先释放缓存再 ensurePrevFrameBuffer 恢复差分基准。
  if (display.ensurePrevFrameBuffer()) {
    // 常态(缓存未占用 / 碎片化不严重时) _prevFb 重建成功, 缓存与 _prevFb 可共存 —— 最优: 快速重绘 + 差分式半刷。
    return;
  }
  // _prevFb 与 52KB 缓存争内存失败: 保留缓存(快速重绘), 接受后续全刷。仅日志打点, 不重置 imageBitmapBuf_。
  LOG_INF("IV", "post-decode _prevFb ensure failed; KEEPING 52KB image cache (fast redraw) — next refresh may full-clear");
  // [2026-11-12 用户指令"弹壁纸弹窗来回闪白, 改用黑色基底"] ensure 失败时启用黑基差分兜底:
  //   否则本页剩余会话每次 displayBuffer 都走 baseless 降级 = 每帧 GC 880ms 全清
  //   (壁纸弹窗内上下选择连闪数次, 2026-11-11 实机 log 连续 5 帧 GC 的根因)。
  //   黑基模式不依赖 _prevFb(差分基准 = 控制器 old RAM 0x10 黑台账): 下一帧先建立黑基准
  //   (哈希未命中 → 一次 GC 同时写黑台账+落图像, 代价与本就要发生的全刷相同), 此后
  //   弹窗导航帧走 LUT_DU 黑台账差分 ~400ms, 不再整屏全清。
  //   注: 本页常态(ensure 成功)仍保持 onEnter 的黑基豁免(:38 setBlackBaseMode(false)),
  //   白底图像走 _prevFb 差分 —— 仅降级场景换黑基, 不违背 2026-11-10 豁免设计。
  //   onExit 无需配套改动: FLASH_SOFT_DU 分支本就 setBlackBaseMode(true), 已开启时幂等
  //   早退(FreeInkDisplay.cpp:708, 不复位建立标志), 下一页首帧照常黑基路径落内容。
#ifdef FLASH_SOFT_DU
  display.setBlackBaseMode(true);
  // [2026-11-12 二次修正] 仅有黑基模式还不够: 调用方若继续推 HALF_REFRESH,
  //   UC8279 驱动(Uc8279Driver.cpp:774 useGc = mode==Full||mode==Half)会把 HALF
  //   当 GC 全清, 黑台账差分永远吃不到(实机 log: blackBaseMode=1 后弹窗帧仍连续
  //   GC(full-clear))。置位后所有推屏点经 frameRefreshMode() 改推 FAST_REFRESH。
  blackBaseFallback_ = true;
#endif
}

// 【作用】本页推屏模式选择器, 所有 displayBuffer 调用统一走这里(成员方法, 注释见 .h 声明处)。
// 【入参】无。
// 【返回值】HalDisplay::RefreshMode — 黑基兜底会话(FLASH_SOFT_DU 且 blackBaseFallback_)
//   返回 FAST_REFRESH(驱动常规帧走 LUT_DU_BLACKBASE 黑台账差分 ~400ms, 无全清);
//   其余情况返回 HALF_REFRESH(保持旧行为)。
HalDisplay::RefreshMode ImageViewerActivity::frameRefreshMode() const {
#ifdef FLASH_SOFT_DU
  if (blackBaseFallback_) return HalDisplay::FAST_REFRESH;
#endif
  return HalDisplay::HALF_REFRESH;
}

void ImageViewerActivity::drawCachedImageToFramebuffer() const {
  // 把 imageBitmap_ 缓存的 1bpp 像素写到 framebuffer(居中)。
  // 像素顺序: bit=0=黑(墨), bit=1=白, packed MSB-first, 与 CoverImage::produceOutput 一致。
  if (!imageBitmapBuf_ || imageOutW_ <= 0 || imageOutH_ <= 0) return;
  const uint8_t* data = imageBitmapBuf_.get();
  const int outW = imageOutW_;
  const int outH = imageOutH_;
  const int dx0 = imageOffsetX_;
  const int dy0 = imageOffsetY_;
  for (int oy = 0; oy < outH; ++oy) {
    for (int ox = 0; ox < outW; ++ox) {
      const size_t byteIdx = (static_cast<size_t>(oy) * outW + ox) >> 3;
      if (byteIdx >= imageBitmapBufSize_) break;  // 安全网(理论上 byteIdx < maxBmpSize)
      const uint8_t bitMask = static_cast<uint8_t>(0x80u >> (ox & 7));
      const bool ink = (data[byteIdx] & bitMask) == 0;  // bit=0 = 黑(墨)
      renderer.drawPixel(dx0 + ox, dy0 + oy, ink);
    }
  }
}

void ImageViewerActivity::buildFailureMessage() {
  // 作用: FsHelpers::hasBmpExtension(path) -> bool, 按扩展名判 BMP(BMP 走 Bitmap 解析,
  //       不走 CoverImage, 没有解码库错误码可透传, 只能笼统报"损坏或不支持")。
  if (FsHelpers::hasBmpExtension(filePath)) {
    snprintf(failMsg_, sizeof(failMsg_), tr(STR_BMP_CORRUPT));
    return;
  }

  // 作用: CoverImage::getLastPngError() / getLastJpegError() -> int, 取最近一次解码的库内部错误码。
  //       两者枚举数值不同(PNG: 3=MEM_ERROR, 5=UNSUPPORTED_FEATURE, 6=INVALID_FILE;
  //       JPEG: 3=UNSUPPORTED_FEATURE, 4=INVALID_FILE, 5=ERROR_MEMORY), 故必须按格式分别 switch。
  if (FsHelpers::hasPngExtension(filePath)) {
    const int e = CoverImage::getLastPngError();
    switch (e) {
      case 3:  // PNG_MEM_ERROR: 解码器对象(~47KB) new 失败 —— 无 PSRAM 板解 PNG 的头号根因
        snprintf(failMsg_, sizeof(failMsg_), tr(STR_PNG_OOM));
        break;
      case 5:  // PNG_UNSUPPORTED_FEATURE: 隔行(Adam7) 或 位深>8
        snprintf(failMsg_, sizeof(failMsg_), tr(STR_PNG_UNSUPPORTED));
        break;
      case 6:  // PNG_INVALID_FILE: 非 PNG / IHDR 长度或 CRC 错 / 文件被截断
        snprintf(failMsg_, sizeof(failMsg_), tr(STR_PNG_CORRUPT));
        break;
      case 7:  // PNG_TOO_BIG: 单行字节数超过 PNG_MAX_BUFFERED_PIXELS
        snprintf(failMsg_, sizeof(failMsg_), tr(STR_PNG_ROW_LARGE));
        break;
      default:
        snprintf(failMsg_, sizeof(failMsg_), tr(STR_PNG_DECODE_FAILED), CoverImage::pngErrorString(e));
        break;
    }
    return;
  }

  const int e = CoverImage::getLastJpegError();
  switch (e) {
    case 5:  // ERROR_MEMORY
      snprintf(failMsg_, sizeof(failMsg_), tr(STR_JPEG_OOM));
      break;
    case 3:  // UNSUPPORTED_FEATURE: 渐进式 / CMYK / 算术编码
      snprintf(failMsg_, sizeof(failMsg_), tr(STR_JPEG_UNSUPPORTED));
      break;
    case 4:  // INVALID_FILE
      snprintf(failMsg_, sizeof(failMsg_), tr(STR_JPEG_CORRUPT));
      break;
    default:
      snprintf(failMsg_, sizeof(failMsg_), tr(STR_JPEG_DECODE_FAILED), CoverImage::jpegErrorString(e));
      break;
  }
}

bool ImageViewerActivity::decodePngLowHeapFallback() {
  // 临时 BMP 落盘路径: /.aireader/ 是本工程持久化根目录(recent.json 同级), 目录必然存在;
  //   每次降级覆盖重写, 不做缓存(与 SleepActivity 的关机壁纸不同, 查看器看图是一次性动作)。
  constexpr const char* kTmpBmp = "/.aireader/iv_png_tmp.bmp";

  // 作用: Storage.openFileForRead("IV", path, src) -> bool, 只读打开源 PNG; 失败=文件被删/卡未挂载。
  HalFile src;
  if (!Storage.openFileForRead("IV", filePath.c_str(), src)) {
    LOG_ERR("IV", "low-heap fallback: open src failed: %s", filePath.c_str());
    return false;
  }
  // 作用: Storage.openFileForWrite("IV", path, dst) -> bool, 覆盖写打开临时 BMP 输出文件。
  HalFile dst;
  if (!Storage.openFileForWrite("IV", kTmpBmp, dst)) {
    LOG_ERR("IV", "low-heap fallback: open dst failed: %s", kTmpBmp);
    src.close();
    return false;
  }

  bool converted = false;
  {
    // 作用: GfxRenderer::FrameBufferLoan(RAII) — 把帧缓冲(3.98"=52992B / 4.2"=48000B)"原地借出"
    //       给 buildscratch 注册表, InflateStream::init 优先从中拿 inflate 状态(~11KB)+32KB 滑窗,
    //       借用期间这两块【零堆消耗】—— 这正是低堆仍能解 PNG 的关键(否则 32KB 滑窗就得吃堆)。
    //       析构时归还(恢复白屏); 借用期间帧缓冲被当 scratch 破坏, 归还后由 drawBitmap 全量重画。
    //       若外层已有借出(嵌套), 本 loan 自动 inert, InflateStream 回退堆分配。
    GfxRenderer::FrameBufferLoan loan(renderer);
    // 作用: PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(src, dst, maxW, maxH) -> bool,
    //       PNG 流式解码(自实现 inflate, 不依赖 PNGdec 的 ~47KB 解码器对象) + Floyd–Steinberg
    //       单级误差扩散 -> 1-bit BMP 写入 dst, 尺寸 fit 到 (screenW_, screenH_) 内。
    //       内部每 8 行喂狗, 不会触发 TWDT。
    converted = PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(src, dst, screenW_, screenH_);
  }  // loan 析构: 归还帧缓冲(白屏), 转换器内部缓冲由自身释放
  src.close();
  // 作用: HalFile::flush() — 把用户态缓冲刷进 SD, 确保下方重读能拿到完整文件。
  dst.flush();
  dst.close();
  if (!converted) {
    LOG_ERR("IV", "low-heap fallback: convert failed: %s", filePath.c_str());
    return false;
  }

  HalFile bmpFile;
  if (!Storage.openFileForRead("IV", kTmpBmp, bmpFile)) {
    LOG_ERR("IV", "low-heap fallback: reopen bmp failed: %s", kTmpBmp);
    return false;
  }
  // 作用: Bitmap(file, dithering=true) — 以"逐行从 SD 流式读 + 抖动"模式包装 BMP, 不整文件进堆;
  //       parseHeaders() 校验 BMP 头合法性。1-bit BMP 展开后只有 0/3 两值, 抖动器对纯黑白输入
  //       是空操作(误差恒为 0), 不会破坏已抖好的图。
  Bitmap bitmap(bmpFile, /*dithering=*/true);
  if (bitmap.parseHeaders() != BmpReaderError::Ok) {
    LOG_ERR("IV", "low-heap fallback: bmp parse failed");
    bmpFile.close();
    return false;
  }

  // 产物已 fit 到 (screenW_, screenH_) 内, 居中即可(尺寸恰好等于屏幕时偏移为 0)。
  int x = (screenW_ - bitmap.getWidth()) / 2;
  int y = (screenH_ - bitmap.getHeight()) / 2;
  if (x < 0) x = 0;
  if (y < 0) y = 0;
  // 作用: renderer.drawBitmap(bitmap, x, y, maxW, maxH, cropX, cropY) —— 按屏盒缩放/居中绘制。
  //       内部已按 bpp<=1 自动转调 drawBitmap1Bit(见 GfxRenderer.cpp:1286), 故 1-bit 产物
  //       可直接复用同一入口, 无需另调 drawBitmap1Bit。
  renderer.drawBitmap(bitmap, x, y, screenW_, screenH_, 0, 0);
  resetTaskWatchdogIfSubscribed();  // 兜底: 超宽图单行抖动(与 BMP 分支同款)
  bmpFile.close();

  imageOutW_ = bitmap.getWidth();
  imageOutH_ = bitmap.getHeight();
  imageOffsetX_ = x;
  imageOffsetY_ = y;
  LOG_INF("IV", "low-heap fallback OK: %s -> %s (%dx%d at %d,%d)", filePath.c_str(), kTmpBmp, imageOutW_,
          imageOutH_, x, y);
  return true;
}

// [2026-10-14] 关机壁纸大小上限: 图片 >1M 不支持设为关机壁纸(用户要求)。
//   阈值 1 MiB = 1024*1024 字节。两个设置入口(ImageViewer 弹框 / FileBrowser 菜单)都在此阈值上拦截,
//   超限直接提示 STR_WALLPAPER_TOO_LARGE 并放弃写入 NVS。
static constexpr uint64_t kMaxPowerOffWallpaperBytes = 1024ULL * 1024;

void ImageViewerActivity::showWallpaperPopup() {
  // 弹框标题用问句文案(对应需求"是否设置当前图片为关机壁纸"): STR_SET_POWER_OFF_WALLPAPER_PROMPT;
  //   选项改为[确认 / 取消], 复用全局统一的 STR_CONFIRM / STR_CANCEL(与 ConfirmationActivity / Settings 一致)。
  //   >>> 该 OptionPopup 弹框是全 App 弹框的标准样式 —— 以后新增弹框一律走 OptionPopup, 不再自绘矩形框。
  //   标题较长(各语言问句), 开 setWrapTitle 自动换行, 不超出对话框边界。
  const char* options[] = {tr(STR_CONFIRM), tr(STR_CANCEL)};
  // 作用: OptionPopup::show(title, options, count, currentIndex, onSelect) —— 选中回调:
  //   idx 0(确认) -> 写入 NVS 并显示 toast; idx 1(取消) -> 仅关闭弹窗, 不做任何事。
  wallpaperPopup_.setWrapTitle(true);  // 问句标题过长时换行, 不被对话框裁切
  wallpaperPopup_.show(tr(STR_SET_POWER_OFF_WALLPAPER_PROMPT), options, 2, 0, [this](int idx) {
    if (idx == 0) {
      // [2026-10-14] 大小拦截: 图片 >1M 直接提示并放弃设置, 不写 NVS(避免超大图在关机渲染时解码失败/超时)。
      uint64_t fileSz = 0;
      {
        // 作用: Storage.openFileForRead("IV", path, f) -> bool, 只读打开; f.fileSize64() 取字节数。
        HalFile f;
        if (Storage.openFileForRead("IV", filePath.c_str(), f)) {
          fileSz = f.fileSize64();
          f.close();
        }
      }
      if (fileSz > kMaxPowerOffWallpaperBytes) {
        GUI.drawPopup(renderer, tr(STR_WALLPAPER_TOO_LARGE));
        // 缓存缺失才重解清残影; 否则下一帧成功路径 clearScreen + 缓存 blit 即清掉 toast 痕迹(不重解)。
        if (!imageBitmapBuf_) needsDecode_ = true;
        requestUpdate();
        return;
      }
      // 作用: NvsStore::instance().setPowerOffWallpaperPath(path) —— 把当前图片绝对路径写入 NVS(poffwp 键),
      //       断电不丢; SleepActivity 的 Custom 分支启动时读它并显示。
      NvsStore::instance().setPowerOffWallpaperPath(filePath);
      // [2026-12-02] 设壁纸成功即自动切 Custom: 设置菜单已隐藏 Power-off Screen 手动切换入口,
      //   行为二态化 —— 设过一次壁纸就一直走壁纸模式, 不用用户再去设置里手动切 Custom。
      //   同步写 RAM + NVS, 与 SleepActivity 渲染开关(SETTINGS.powerOffScreen)及 Web API 口径一致。
      SETTINGS.powerOffScreen = CrossPointSettings::POWER_OFF_CUSTOM;
      NvsStore::instance().setPowerOffScreen(CrossPointSettings::POWER_OFF_CUSTOM);
      GUI.drawPopup(renderer, tr(STR_SET_POWER_OFF_WALLPAPER));  // 与 FileBrowser 一致的 toast(设置关机壁纸)
    }
    // 关闭弹窗后: 若 1bpp 缓存仍在(常态), 下一帧 render 成功路径会用 clearScreen + drawCachedImageToFramebuffer
    //   即时清掉弹窗残影, 无需整张重解码; 仅当缓存缺失(BMP / 缓存分配失败)才需要整张重解码。
    //   不再无脑 needsDecode_=true —— 否则每次选完选项又会重解 ~4s(用户 10-23 反馈)。
    if (!imageBitmapBuf_) {
      needsDecode_ = true;  // 缓存缺失: 退化为整张重解码清残影
    }
    requestUpdate();
  });
}

void ImageViewerActivity::loop() {
  // 保持 CPU 轮询, 使首次按键即生效
  Activity::loop();

  // 弹窗激活时, 所有输入交给 OptionPopup 消费(上下选择 / Confirm 确认 / Back 取消)
  if (wallpaperPopup_.isActive()) {
    wallpaperPopup_.handleInput(mappedInput, [this]() { requestUpdate(); });
    return;
  }

  // [2026-11-14 e39p1_touch] 点图片 = 确认键: 弹"是否设置当前图片为关机壁纸"确认框。
  // 作用: wasTapAsConfirm(true) —— 本帧内容区一次干净点击折算成 Button::Confirm 短按;
  //       排除底部提示带 + 20px 容差, 保证点 Back/Confirm/左右提示词仍走 hint tap 合成
  //       按键(切图/返回), 不会同时弹确认框。横滑切图不产生 tap, 互不干扰。
  const bool tapAsConfirm = mappedInput.wasTapAsConfirm(true);

  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    // [2026-09-24 修复] 从文件浏览器(经 goToReader→ReaderActivity.isImageFile 的 replaceActivity)打开的图片:
    //   本活动是 replace 进来的(父活动 FileBrowser/Reader 已被销毁, 活动栈为空), 若直接 finish() 弹栈会因栈空
    //   回 Home(见 log "No more activities on stack, going home"), 丢失"打开图片前的目录位置"。
    //   改走 goToFileBrowser(filePath): 重建文件浏览器并定位到本图所在目录(选中本图), 与 BmpViewerActivity::loop
    //   的 Back 处理(activityManager.goToFileBrowser(filePath))完全同构, 也与 main.cpp reopenType==6 分支的恢复目标一致。
    //   作用: activityManager.goToFileBrowser(path) —— replaceActivity 重建 FileBrowserActivity, 构造时收到文件路径
    //         会自动 extractFolderPath 取父目录并 findEntry 选中本图; SD 未就绪时由 FileBrowserActivity 自身提示插卡。
    activityManager.goToFileBrowser(filePath);
    return;
  }

  // 【用 wasPressed 而非 wasReleased · 与全 App 对齐】SettingsActivity.cpp:184 与 OptionPopup
  //   (OptionPopup.h:89-107, 全部按键)都用【按下沿】wasPressed; 本页原先特立独行用【抬起沿】wasReleased。
  //   两者不对称性在于: 一次点击的"抬起"发生在"按下"之后若干帧, 这中间窗口足够完成 Activity 切换
  //   (FileBrowser 在 wasReleased 上开图 -> 同帧切 Reader -> Reader::onEnter 再切 ImageViewer),
  //   于是"抬起沿"会作为【尾随事件】落到新页面上被误消费; 而"按下沿"在其发生的那一刻就被当时的页面
  //   消费掉了, 不存在尾随。更关键的是: InputManager::update() 每轮把 pressedEvents/releasedEvents 清零
  //   (InputManager.cpp:539-540), 但主 loop 在墨水屏渲染时会阻塞数百毫秒, 合成键更是跨 5 轮
  //   (HalGPIO.h:74 SYNTH_HOLD_UPDATES=3), 边沿归属的时序更松 -> 只有 wasReleased 会被尾沿打到。
  //   结论: 用 wasPressed 后, 任何"泄漏的抬起沿"都不可能满足 wasPressed, 结构上免疫。
  //
  // 【守卫 decodeOk_】必须等图成功上屏才允许弹 OptionPopup。
  //   修复"打开图片立刻看到弹框、看不到图"的 bug —— 根因是 Reader→ImageViewer 切换极快,
  //   边沿落在本页第一次 loop() 里, 立刻触发 showWallpaperPopup(); 而 render() 在 popup 激活时早退,
  //   decodeInline() 永远不被调用, 帧缓冲一直是白底, popup 白色矩形画在白底上就只剩弹框本身。
  //   decodeOk_=false 时一律吞掉 Confirm, 让首帧先走 decodeInline 上图, 之后再按才弹框(画在图上)。
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm) || tapAsConfirm) {
    if (decodeOk_) {
      showWallpaperPopup();
      requestUpdate();
    }
    return;
  }
}

void ImageViewerActivity::render(RenderLock&&) {
  // 弹框激活: 主动重画 image + 叠 popup, 不依赖 framebuffer 残留。
  //   【2026-08-31 修复】根因是 OptionPopup::processRender() 内部调 renderer.displayBuffer() 不带参数,
  //   即默认 FULL_REFRESH → e-ink GC 强波形 → 抹掉之前的 image 像素 → 用户只看到全白 + popup。
  //   修复: 弹 popup 时不走 processRender, 自己分四步走:
  //     ① clearScreen             (清残留像素, 避免 DU 叠加残影)
  //     ② 重画底图                  (imageBitmap_ 缓存 / 重新解码 drawBitmap)
  //     ③ wallpaperPopup_.render   (只画 dialog, 不推屏)
  //     ④ 按钮提示 + HALF_REFRESH   (半刷推屏, image + popup 一起上, 不走 GC 强波形)
  //   流程与 FileBrowserActivity.cpp:557-562 同款(clearScreen + 重画内容 + 画 popup + 推屏), 但本 Activity
  //   image 已知稳定, 用 HALF_REFRESH 不走 GC(FULL_REFRESH 会黑闪一下)。
  if (wallpaperPopup_.isActive()) {
    renderer.clearScreen();
    if (decodeOk_) {
      if (imageBitmapBuf_) {
        // 快速路径: 1bpp 缓存 → framebuffer (PNG/JPEG 直写分支)
        drawCachedImageToFramebuffer();
      } else {
        // 慢速路径: BMP / 缓存分配失败, 重新解码
        decodeAndPlot();
        ensurePrevFbAfterDecode();   // [2026-09-22 修复] 重建 _prevFb, 失败则弃缓存, 杜绝偶发全刷
      }
    } else {
      // [2026-10-19] 失败文案二选一: >3MB 命中"图片太大"，其余"不支持展示"。
      //   [2026-10-19 二次改] 单行 drawCenteredText 横向超屏, 改为自动换行弹框(用户要求)。
      ivDrawFailureMessageBox(renderer, sizeTooLarge_ ? tr(STR_IMAGE_TOO_LARGE) : tr(STR_UNSUPPORTED_IMAGE),
                              screenW_, screenH_);
    }
    // 在刚画的底图之上叠 popup dialog(popup.render 不调 displayBuffer, 由我们自己推)
    wallpaperPopup_.render(renderer);
    // 底部按钮提示(Back / Select / Left / Right) — 与 processRender 同款
    const auto popupLabels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
    GUI.drawButtonHints(renderer, popupLabels.btn1, popupLabels.btn2, popupLabels.btn3, popupLabels.btn4);
    // 半刷推屏(避免 GC 强波形擦掉底图 — 这是核心修复)
    // [2026-11-12 二次修正] 黑基兜底会话下 HALF 在 UC8279 上=GC 全清(即本 bug 根因),
    //   改 frameRefreshMode(): 兜底时 FAST_REFRESH → 驱动 LUT_DU_BLACKBASE 黑台账差分 ~400ms。
    renderer.displayBuffer(frameRefreshMode());
    popupWasActive_ = true;  // 记录"本帧弹窗在激活", 供下一帧检测关闭
    return;
  }

  // 弹窗刚关闭 -> 仅当 1bpp 缓存缺失(BMP / 缓存分配失败)才整张重解码; 缓存仍在时,
  //   下方成功路径会 clearScreen + drawCachedImageToFramebuffer 即时清掉弹窗残影(无重解码)。
  //   修复"图已解好、选完选项又重解 ~4s"的回退 bug(用户 10-23 反馈: Confirm/Cancel 后图片重新进入解码)。
  if (popupWasActive_ && !imageBitmapBuf_) {
    needsDecode_ = true;
  }
  popupWasActive_ = false;

  if (needsDecode_) {
    needsDecode_ = false;
    decodeInline();  // 内联同步解码并推屏(含占位 / 成功 / 失败三态)
    return;
  }

  if (!decodeOk_) {
    // 解码失败: 堆不足 / 非 PNG·JPEG·BMP / 文件损坏 / >3MB -> 统一提示退回。
    //   [2026-10-19] >3MB 预检命中显示"图片太大，不支持查看", 其余显示"不支持展示"; 根因仅日志透出。
    //   [2026-10-19 二次改] 单行 drawCenteredText 横向超屏, 改为自动换行弹框(用户要求)。
    renderer.clearScreen();
    ivDrawFailureMessageBox(renderer, sizeTooLarge_ ? tr(STR_IMAGE_TOO_LARGE) : tr(STR_UNSUPPORTED_IMAGE),
                            screenW_, screenH_);
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer(frameRefreshMode());
    return;
  }

  // 解码成功: 清屏重画底图 + 底部按钮提示后推一次。
  //   [2026-09-08 全白屏修复] 原快速路径"不重解不重清屏, 信任帧缓冲仍是完整图片"不成立:
  //   本页内联解码耗时 ~5s(图大时更久), 期间空闲断屏(kScreenIdleOffMs=3s)把 g_screenPowered
  //   置 false; 解码完 decodeInline 直接推屏, 驱动层自行复活了控制器, 但 g_screenPowered
  //   仍为 false(铁证: 图片上屏后 MEM 日志 PWR(GPIO12):OFF)。随后电池图标/USB 事件触发的
  //   requestUpdate 渲染, 预渲染钩子走 screenPowerOn() → display.begin() → begin 内部
  //   无条件 memset(frameBuffer0, 0xFF) 抹白主帧缓冲(FreeInkDisplay.cpp:195), 快速路径
  //   只画按钮提示就推屏 => 用户看到"图显示了一下就全白"。
  //   改为与弹窗分支同一套重画逻辑: 有 1bpp 缓存走缓存 blit(快), 无缓存(BMP/缓存分配失败)
  //   重解码兜底(慢)。重画只在低频事件(电池档位变化等)发生, 成本可接受。
  renderer.clearScreen();  // 重建底图前清白(begin() 抹白或残留旧按钮提示都归零)
  if (imageBitmapBuf_) {
    drawCachedImageToFramebuffer();  // 快速路径: 1bpp 缓存 → 帧缓冲(居中逐像素 blit)
  } else {
    decodeAndPlot();                 // 慢速路径: BMP / 缓存缺失, 重新解码直写(与弹窗分支一致)
    ensurePrevFbAfterDecode();   // [2026-09-22 修复] 重建 _prevFb, 失败则弃缓存, 杜绝偶发全刷
  }
  //   底部 Confirm 提示复用 STR_SET_POWER_OFF_WALLPAPER 文案(画在 btn2=Confirm 位), 与弹框选项、FileBrowser 入口保持一致;
  //   btn1=Back 提示 tr(STR_BACK), 引导用户退出。
  const auto labels = mappedInput.mapLabels("", "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(frameRefreshMode());
}
