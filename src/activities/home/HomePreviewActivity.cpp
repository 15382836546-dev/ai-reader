#include "HomePreviewActivity.h"

#ifdef E39P1_PREVIEW_HOME

// ===========================================================================
// HomePreviewActivity.cpp — [env:e39p1_preview] 专用首页实现
// ---------------------------------------------------------------------------
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <Arduino.h>                       → millis()(SD 后台轮询节流)。
//   <SdCardFontSystem.h>              → 全局 sdFontSystem: fontsDiscovered()/begin(renderer),
//                                        SD 挂载后补扫中文字体, 否则书名是豆腐块。
//   <GfxRenderer.h>                   → drawText/drawRect/drawRoundedRect/fillRect/drawPixel/
//                                        getTextWidth/truncatedText/displayBuffer 绘图 API。
//   <HalStorage.h>                    → Storage.ready()/begin()(SD 状态与按需重挂)。
//   <I18n.h>                          → StrId::STR_HOME_PHONE_PUSH(云端跳板页标题)。
//   <Utf8.h>                          → utf8NextCodepoint()(最近阅读书名"至少两个字"截断器逐码点推进)。
//   <algorithm> / <cstdio>            → std::min / snprintf(进度百分比格式化)。
//   "RecentBooksStore.h"              → RECENT_BOOKS 单例(getBooks/isMissing), RecentBook 数据。
//   "CrossPointSettings.h"             → 本文件未直接读设置, 由 GUI.drawButtonHints 内部读取。
//   "MappedInputManager.h"            → 按键释放沿 / 触摸点击 / 滑动 API。
//   "NvsStore.h"                      → setReopenFile(19, "")(云端入口静默重启续开标记)。
//   "SilentRestart.h"                 → kNavHome / recordNavigation()(静默重启恢复路径记录)。
//   "activities/util/EmptyActivity.h" → 云端入口"启动中"跳板页。
//   "components/UITheme.h"            → GUI.drawButtonHints(底部四标签)。
//   "components/icons/home96.h"       → BookIcon96/FolderIcon96/TransferIcon96/SettingsIcon96
//                                        (e39p1 原首页 96px 抗锯齿位图, 本页缩到 64px 使用)。
//   "images/Logo100.h"                → Logo100(100x100 1bpp, bit==0=有墨), e39p1 原首页无封面时的占位书标,
//                                        本页在"正在读"与"最近阅读"的占位封面框内居中缩放绘制。
//   "fontIds.h"                       → UI_12_FONT_ID(占位/空态文案)、
//                                        NOTOSANS_12_FONT_ID(顶部/时长/四按钮/12pt 文案)与
//                                        NOTOSANS_14_FONT_ID(最近阅读书名 14pt),
//                                        配合 preview-only 12pt 钳位放开按字号走 SD 字体。
//   "Logging.h"                       → LOG_INF/LOG_DBG/LOG_ERR。
// ===========================================================================

#include <Arduino.h>
#include <SdCardFontSystem.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Utf8.h>

#include <algorithm>
#include <cstdio>

#include "MappedInputManager.h"
#include "NvsStore.h"
#include "RecentBooksStore.h"
#include "SilentRestart.h"
#include "activities/util/EmptyActivity.h"
#include "components/UITheme.h"
#include "components/icons/home96.h"  // e39p1 原首页 96px 图标: BookIcon96/FolderIcon96/TransferIcon96/SettingsIcon96
#include "images/Logo100.h"            // e39p1 原首页无封面占位书标: Logo100 (100x100, 1bpp, bit==0=有墨)
#include "fontIds.h"
#include "Logging.h"

namespace {

// 截图基准分辨率(3.98" 竖屏 552x768); 实际屏宽高按比例缩放, 便于以后换玻璃不重写坐标。
constexpr int kRefW = 552;
constexpr int kRefH = 768;

int sx(const GfxRenderer& renderer, int v) { return v * renderer.getScreenWidth() / kRefW; }
int sy(const GfxRenderer& renderer, int v) { return v * renderer.getScreenHeight() / kRefH; }

// 右对齐文本: right = 文本右边缘 x。
void drawTextRight(GfxRenderer& renderer, int fontId, int right, int y, const char* text) {
  // 作用: getTextWidth() 返回该字体渲染 text 的像素宽度, 用于右对齐时反推起点 x。
  const int w = renderer.getTextWidth(fontId, text);
  // 作用: drawText() 负责 CJK 回退字体解析、UTF-8 逐字渲染; black=true 画黑字。
  renderer.drawText(fontId, right - w, y, text, true);
}

// 把 int 百分比钳到 [0,100] 后格式化成 "N%"。
void formatProgress(int raw, char* out, size_t cap) {
  int pct = raw;
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  // 作用: snprintf() 把进度写成 C 字符串; cap 限制缓冲写入长度, 避免溢出。
  snprintf(out, cap, "%d%%", pct);
}

// 作用: 把 1bpp 位图(行主序 MSB-first, bit==0=有墨)最近邻缩放到 dstSize 逐像素绘制。
//       drawImage() 只做字节 blit 不缩放, drawIcon() 只接受原生边长, 故缩放必须逐像素。
//       方向映射与 GfxRenderer::drawIcon 完全一致: 源(row,col) -> 逻辑(srcSize-1-row, col)。
//       drawIcon 注释明确该映射"复现 blit 在 Portrait 下的视觉结果", 而 Logo100 注释说明它已按
//       90deg CCW 预编码、配合 drawImage 字节 blit 才是正向 —— 所以同一映射画 Logo 也是正向, 不会转 90 度。
// 入参: renderer=绘制目标; bitmap=1bpp 位图; x/y=缩放后左上角; srcSize=源边长(96/100);
//       dstSize=屏上边长(图标 64 / 主封面 Logo 56 / 小卡 Logo 44)。
// 返回值: 无。
void drawScaled1BitBitmap(const GfxRenderer& renderer, const uint8_t* bitmap, int x, int y, int srcSize, int dstSize) {
  if (bitmap == nullptr || srcSize <= 0 || dstSize <= 0) return;
  const int srcRowBytes = (srcSize + 7) / 8;
  for (int row = 0; row < srcSize; ++row) {
    for (int col = 0; col < srcSize; ++col) {
      const uint8_t byte = bitmap[row * srcRowBytes + (col >> 3)];
      if (((byte >> (7 - (col & 7))) & 1) != 0) continue;  // 位 1 = 空白, 跳过
      const int dx = x + (srcSize - 1 - row) * dstSize / srcSize;
      const int dy = y + col * dstSize / srcSize;
      // 作用: drawPixel() 把单像素写到帧缓冲; black=true=画黑。
      renderer.drawPixel(dx, dy, true);
    }
  }
}

// 作用: 在占位封面框内居中画 e39p1 同款 Logo100 —— 复刻 LyraTheme 无封面分支
//       (drawImage(Logo100, coverX+(coverW-100)/2, coverY+(coverH-100)/2, 100, 100)) 的布局,
//       仅把边长从 100 按目标框等比缩到 logoSize, 保留书标骨架而不解码真实封面。
// 入参: renderer=绘制目标; frameX/frameY/frameW/frameH=占位封面框左上与宽高(已 sx/sy 缩放);
//       logoSize=Logo 在屏上的边长(正方形, 等比缩放不变形)。
// 返回值: 无。
void drawCoverLogo(const GfxRenderer& renderer, int frameX, int frameY, int frameW, int frameH, int logoSize) {
  constexpr int kLogoSrcSize = 100;  // Logo100.h 声明的原生边长
  const int logoX = frameX + (frameW - logoSize) / 2;
  const int logoY = frameY + (frameH - logoSize) / 2;
  // 作用: drawScaled1BitBitmap() 逐像素把 100x100 Logo 缩到 logoSize 并居中落笔。
  drawScaled1BitBitmap(renderer, Logo100, logoX, logoY, kLogoSrcSize, logoSize);
}

// 作用: 统计字符串里的"可见字符"数(U+2026 省略号不算), 用于最近阅读书名至少保留两个实字。
// 入参: s — UTF-8 文本。【返回值】可见码点个数。
int countVisibleChars(const std::string& s) {
  const unsigned char* p = reinterpret_cast<const unsigned char*>(s.c_str());
  int n = 0;
  uint32_t cp = 0;
  // 作用: utf8NextCodepoint() 逐码点推进指针, UTF-8 非法序列返回 0 结束。
  while ((cp = utf8NextCodepoint(&p)) != 0) {
    if (cp != 0x2026) ++n;  // 省略号不算"显示出来的字"
  }
  return n;
}

// 作用: 取 UTF-8 文本前 n 个码点(按字节原样拷贝, 不重新编码)。
// 入参: s — 原文; n — 需要的码点数。【返回值】前 n 个码点组成的子串; 不足时返回全部原文。
std::string firstNChars(const std::string& s, int n) {
  const unsigned char* p = reinterpret_cast<const unsigned char*>(s.c_str());
  std::string out;
  for (int i = 0; i < n; ++i) {
    const char* before = reinterpret_cast<const char*>(p);
    // 作用: utf8NextCodepoint() 消费一个完整 UTF-8 码点, p 指向下一个码点起点。
    if (utf8NextCodepoint(&p) == 0) break;
    out.append(before, reinterpret_cast<const char*>(p) - before);
  }
  return out;
}

// 作用: 最近阅读卡书名截断器 —— 先按可用宽度截断, 若只剩 0/1 个实字, 强制取原文前两个字 + 省略号。
// 入参: renderer — 渲染器(取字体度量); raw — RECENT_BOOKS.title; maxW — 最大像素宽度。
// 返回值: 可安全绘制的 UTF-8 书名(至少两个可见字符, 除非原文本身不足两字)。
std::string recentCardTitle(GfxRenderer& renderer, const std::string& raw, int maxW) {
  // 作用: truncatedText() 按 resolved 字体度量做像素级截断, 超长时带省略号。
  std::string title = renderer.truncatedText(NOTOSANS_14_FONT_ID, raw.c_str(), maxW);
  if (countVisibleChars(title) >= 2 || raw.empty()) return title;
  const std::string two = firstNChars(raw, 2);
  return (two == raw) ? two : two + "\xE2\x80\xA6";  // UTF-8 "…"
}

// 进程级 SD 轮询放弃标志: goHome() 每次会 new 一个新 Activity, 若放成员里会反复重试 5 次。
bool s_sdPollGaveUp = false;
constexpr unsigned long kSdPollIntervalMs = 500;
constexpr int kSdPollMaxAttempts = 5;

}  // namespace

// ---------------------------------------------------------------------------
// HomePreviewActivity::loadRecentBooks
// 【作用】从 RECENT_BOOKS 复制最近阅读列表(与 RecentBooksPickerActivity 同源), 过滤已丢失文件。
// 【入参】无。【返回值】无。副作用: 刷新 recentBooks_, 供渲染与点击打开使用。
// ---------------------------------------------------------------------------
void HomePreviewActivity::loadRecentBooks() {
  recentBooks_.clear();
  const auto& books = RECENT_BOOKS.getBooks();
  for (const RecentBook& book : books) {
    // 作用: RecentBooksStore::isMissing() 检查书在 SD 上是否还存在, 避免点了打不开。
    if (RecentBooksStore::isMissing(book)) continue;
    recentBooks_.push_back(book);
    // 预览页只画占位封面框, 不解码真实封面; 清掉内存副本的封面路径(不动持久化原始记录)。
    recentBooks_.back().coverBmpPath.clear();
    if (recentBooks_.size() >= 2) break;  // 截图只有两本书卡。
  }
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::pollSdCardInBackground
// 【作用】开机 SD 未就绪时, 在首页后台每 500ms 重试挂载(最多 5 次); 成功后补读书目和字体。
//          main.cpp 故意把 SD mount 推迟给首页, 本函数必须保留, 否则预览固件无卡开机后永远空列表。
// 【入参】无。【返回值】无。副作用: Storage.begin() / reloadSdBackedStores() / requestUpdate()。
// ---------------------------------------------------------------------------
void HomePreviewActivity::pollSdCardInBackground() {
#ifdef E39P1_NO_SD
  return;  // PSRAM 实验 env 无 SD 总线, 不碰硬件。
#else
  // 作用: Storage.ready() 查询 SD 是否已挂载; 已挂载时只兜底补扫字体。
  if (Storage.ready()) {
    // 作用: sdFontSystem.fontsDiscovered() 区分"真扫过"与"SD 未就绪被跳过"。
    if (!sdFontSystem.fontsDiscovered()) {
      LOG_INF("HOMEPREV", "SD mounted but fonts not discovered; catch-up begin()");
      // 作用: SdCardFontSystem::begin() 扫 /.fonts + /fonts 并注册中文字体到 renderer。
      sdFontSystem.begin(renderer);
      requestUpdate();
    }
    return;
  }
  if (s_sdPollGaveUp) return;
  const unsigned long now = millis();
  if (sdPollAttempts_ > 0 && now - sdPollLastMs_ < kSdPollIntervalMs) return;

  if (sdPollAttempts_ >= kSdPollMaxAttempts) {
    s_sdPollGaveUp = true;
    requestUpdate();  // 闸门翻转后补推一帧, 避免停在 boot splash。
    return;
  }
  sdPollLastMs_ = now;
  sdPollAttempts_++;

  // 作用: Storage.begin() 走 SDCardManager::begin() 完整重挂(拉电→host/slot/card init→扇区校验)。
  if (!Storage.begin()) {
    LOG_INF("HOMEPREV", "SD poll %d/%d: still not ready", sdPollAttempts_, kSdPollMaxAttempts);
    return;
  }
  LOG_INF("HOMEPREV", "SD poll %d/%d: mounted, reload stores", sdPollAttempts_, kSdPollMaxAttempts);
  // 作用: Activity::reloadSdBackedStores() 补读 setup() 因卡未就绪跳过的 APP_STATE/RECENT_BOOKS 等。
  reloadSdBackedStores();
  // 作用: sdFontSystem.begin() 无条件重扫并注册 CJK 字体, 保证中文书名不缺字。
  sdFontSystem.begin(renderer);
  loadRecentBooks();
  requestUpdate();
#endif
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::onEnter
// 【作用】进入首页: 重置输入守卫/轮询计数, 读取最近阅读数据, 恢复初始焦点并记录导航路径。
// 【入参】无。【返回值】无。
// ---------------------------------------------------------------------------
void HomePreviewActivity::onEnter() {
  // 作用: Activity::onEnter() 基类入口(记 onEnter 生命周期, 子类统一先调)。
  Activity::onEnter();

  sdPollAttempts_ = 0;
  sdPollLastMs_ = millis();
  backPressSeen_ = false;
  confirmPressSeen_ = false;
  // [2026-11-17] 用户要求默认选中"书籍"(槽 1), 并显示选择框让焦点可见。
  selectionVisible_ = true;
  selectorIndex_ = 1;

  // 静默重启直进功能页时 store 可能从未 load: SD 已就绪但列表空则补读一次。
  static bool s_storesCatchupDone = false;
  if (!s_storesCatchupDone && Storage.ready() && RECENT_BOOKS.getBooks().empty()) {
    // 作用: 补读 SD 后端 store(见 pollSdCardInBackground 同名调用点)。
    reloadSdBackedStores();
    s_storesCatchupDone = true;
  }
  loadRecentBooks();

  // 调用方点名的来源页只影响预览页四按钮的初始焦点, 不触碰原 HomeActivity 的 NVS "homesel"。
  switch (initialMenuItem_) {
    case HomeMenuItem::RETURN_TO_READING: selectorIndex_ = 0; break;  // 正在读
    case HomeMenuItem::FILE_BROWSER: selectorIndex_ = 2; break;       // 文件夹
    case HomeMenuItem::PHONE_PUSH: selectorIndex_ = 3; break;        // 云端
    case HomeMenuItem::SETTINGS_MENU: selectorIndex_ = 4; break;     // 设置
    default: selectorIndex_ = 1; break;                              // NONE -> 书籍(用户要求默认)
  }

  // 作用: recordNavigation() 把当前界面=home 写入静默重启导航记录, 便于异常恢复回本页。
  recordNavigation(kNavHome, selectorIndex_);
  requestUpdate();
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::onExit
// 【作用】离开首页清掉输入守卫(本页不做持久化, 选择焦点每次进首页从默认开始)。
// 【入参】无。【返回值】无。
// ---------------------------------------------------------------------------
void HomePreviewActivity::onExit() { Activity::onExit(); }

// ---------------------------------------------------------------------------
// HomePreviewActivity::getSlotCount / isSlotEnabled
// 【作用】给方向键循环与触摸命中提供统一的"有效槽位表"。
// 【入参】slot — 0=正在读, 1..4=四按钮, 5..6=最近阅读卡。
// 【返回值】getSlotCount=槽位总数; isSlotEnabled=该槽位当前是否可激活。
// ---------------------------------------------------------------------------
int HomePreviewActivity::getSlotCount() const {
  return 5 + std::min(2, static_cast<int>(recentBooks_.size()));
}

bool HomePreviewActivity::isSlotEnabled(int slot) const {
  if (slot == 0) return !recentBooks_.empty();
  if (slot >= 1 && slot <= 4) return true;
  if (slot >= 5 && slot <= 6) return (slot - 5) < static_cast<int>(recentBooks_.size());
  return false;
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::slotRect
// 【作用】返回某槽位在屏幕上的点击矩形(与 render() 的绘制几何严格一致)。
// 【入参】slot — 见 isSlotEnabled。【返回值】Rect(x, y, w, h), 无效槽位返回零面积 Rect。
// ---------------------------------------------------------------------------
Rect HomePreviewActivity::slotRect(int slot) const {
  if (slot == 0) return Rect{sx(renderer, 44), sy(renderer, 118), sx(renderer, 464), sy(renderer, 190)};
  if (slot >= 1 && slot <= 4) {
    // 按钮比初版高 13px(103->116): 容纳 64px e39p1 图标 + 12pt 文字 + 底部 10px 余量。
    // y 相应上移 7px, 保持按钮中心与初版一致(352+51.5 ≈ 345+58)。
    return Rect{sx(renderer, 44 + (slot - 1) * 116), sy(renderer, 345), sx(renderer, 103), sy(renderer, 116)};
  }
  if (slot >= 5 && slot <= 6) {
    // 封面缩小 92x126 -> 76x104; 命中区 86x161(覆盖封面+14pt书名+再下移 11px 的进度条)。
    return Rect{sx(renderer, 43 + (slot - 5) * 106), sy(renderer, 520), sx(renderer, 86), sy(renderer, 161)};
  }
  return Rect{0, 0, 0, 0};
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::moveSelection
// 【作用】方向键/滑动在有效槽位间循环移动, 跳过无书时的空槽。
// 【入参】forward — true=下一个(Down/Right), false=上一个(Up/Left)。
// 【返回值】无。副作用: 显示选择框 + requestUpdate()。
// ---------------------------------------------------------------------------
void HomePreviewActivity::moveSelection(bool forward) {
  const int count = getSlotCount();
  if (count <= 1) return;
  for (int step = 0; step < count; ++step) {
    selectorIndex_ = forward ? (selectorIndex_ + 1) % count : (selectorIndex_ - 1 + count) % count;
    if (isSlotEnabled(selectorIndex_)) break;
  }
  selectionVisible_ = true;
  requestUpdate();
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::openBook
// 【作用】以"来源=主页"打开一本书(阅读器退出后回本预览首页)。
// 【入参】path — 书籍在 SD 上的完整路径。【返回值】无; 无卡时弹提示并停留。
// ---------------------------------------------------------------------------
void HomePreviewActivity::openBook(const std::string& path) {
  // 作用: requireSdCard() 无卡时弹 "Please insert SD card" 并返回 false。
  if (!requireSdCard()) return;
  // 作用: goToReader() 切到阅读器; origin 默认 None → 退出回主页(本预览页)。
  activityManager.goToReader(path);
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::openCloud
// 【作用】复用原首页"云端"入口: 打开即静默重启进 PhonePushActivity, 避免 TLS 拉取吃 Home 堆碎片。
// 【入参】无。【返回值】无。
// ---------------------------------------------------------------------------
void HomePreviewActivity::openCloud() {
  if (!requireSdCard()) return;
  // 作用: setReopenFile(19, "") 写 NVS, 重启后 main.cpp 按 type=19 直进云端页。
  NvsStore::instance().setReopenFile(19, "");
  // 作用: replaceActivity() 用"启动中"跳板页替换当前页, 跳板首帧后触发静默重启。
  activityManager.replaceActivity(
      std::make_unique<EmptyActivity>(renderer, mappedInput, StrId::STR_HOME_PHONE_PUSH));
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::activateSlot
// 【作用】把一个槽位的"点击/Confirm"翻译成实际跳转。
// 【入参】slot — 见 isSlotEnabled。【返回值】无。
// ---------------------------------------------------------------------------
void HomePreviewActivity::activateSlot(int slot) {
  if (!isSlotEnabled(slot)) return;
  switch (slot) {
    case 0:
      openBook(recentBooks_[0].path);
      break;
    case 1:  // 书籍: 与最近阅读选择器联动, 空列表时退回文件浏览器。
      if (recentBooks_.empty()) {
        if (requireSdCard()) activityManager.goToFileBrowser();
      } else {
        activityManager.goToRecentBooksPicker();
      }
      break;
    case 2:  // 文件夹
      if (requireSdCard()) activityManager.goToFileBrowser();
      break;
    case 3:  // 云端
      openCloud();
      break;
    case 4:  // 设置: 延迟切换, 避免在 Home::loop 栈内销毁自己。
      activityManager.requestGoToSettings();
      break;
    default: {  // 5/6: 最近阅读卡片
      const int idx = slot - 5;
      if (idx >= 0 && idx < static_cast<int>(recentBooks_.size())) openBook(recentBooks_[idx].path);
      break;
    }
  }
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::loop
// 【作用】处理 SD 兜底轮询、方向键/滑动导航、背键/Confirm、触摸点击。
// 【入参】无。【返回值】无。
// ---------------------------------------------------------------------------
void HomePreviewActivity::loop() {
  pollSdCardInBackground();

  // 残留释放沿守卫: 上一页松开时切进本页, 那一下不能当成点击。
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) backPressSeen_ = true;
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) confirmPressSeen_ = true;

  // 作用: onPressAndContinuous() = 按下触发一次 + 长按到阈值后按间隔连发。
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Up}, [this] { moveSelection(false); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Left}, [this] { moveSelection(false); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Down}, [this] { moveSelection(true); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Right}, [this] { moveSelection(true); });

  // 作用: wasSwipe() 取本次输入的手指滑动方向, 与方向键共用 moveSelection 语义。
  switch (mappedInput.wasSwipe()) {
    case MappedInputManager::SwipeDir::Up:
    case MappedInputManager::SwipeDir::Left: moveSelection(false); return;
    case MappedInputManager::SwipeDir::Down:
    case MappedInputManager::SwipeDir::Right: moveSelection(true); return;
    default: break;
  }

  // 背键: 与原首页一致, 直接打开最近一本(需本页见过按下沿)。
  if (mappedInput.wasReleased(MappedInputManager::Button::Back) && backPressSeen_ && !recentBooks_.empty()) {
    openBook(recentBooks_[0].path);
    return;
  }

  // 触摸 tap: 命中哪格直接激活哪格(支持卡片/按钮/底部区域之外的一切可见元素)。
  int tx = 0, ty = 0;
  if (mappedInput.wasScreenTapped(tx, ty)) {
    const int count = getSlotCount();
    for (int slot = 0; slot < count; ++slot) {
      const Rect r = slotRect(slot);
      if (tx >= r.x && tx < r.x + r.width && ty >= r.y && ty < r.y + r.height) {
        selectorIndex_ = slot;
        selectionVisible_ = true;
        activateSlot(slot);
        return;
      }
    }
  }

  // Confirm: 激活当前选择(未动过方向键时默认 slot 0 = 正在读)。
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) && confirmPressSeen_) {
    activateSlot(selectorIndex_);
  }
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::drawBattery
// 【作用】按截图在右上角画一枚简易电池(固定满格, 预览页UI元素)。
// 【入参】无。【返回值】无。
// ---------------------------------------------------------------------------
void HomePreviewActivity::drawBattery() {
  const int x = sx(renderer, 483), y = sy(renderer, 27);
  const int w = sx(renderer, 31), h = sy(renderer, 12);
  // 作用: drawRoundedRect(x,y,w,h,lineWidth,cornerRadius,true) 画 1px 圆角外框。
  renderer.drawRoundedRect(x, y, w, h, 2, 3, true);
  // 作用: fillRect() 用黑色填充电量格(预览页固定显示满电)。
  renderer.fillRect(x + 3, y + 3, w - 8, h - 6, true);
  renderer.fillRect(x + w, y + 4, sx(renderer, 3), h - 8, true);
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::drawCurrentBook
// 【作用】画"正在读 / 连续阅读 61 天 / 书名 / 阅读进度 / 时长 / 继续阅读"区块。
// 【入参】无。【返回值】无。
// ---------------------------------------------------------------------------
void HomePreviewActivity::drawCurrentBook() {
  // 【字号说明】preview 已放开 12pt 钳位: 固定 UI 文案显式用 NOTOSANS_12_FONT_ID,
  // 中文走 SD 12pt(无卡回落 flash 14pt), 数字/ASCII 也统一 12pt。
  // 顶部两行标题: 右侧"连续阅读 61 天"是用户指定的固定文案。
  // [2026-11-17] 两行整体上移 12px(74/78 -> 62/66), 缩小与上方电池行之间的空白。
  renderer.drawText(NOTOSANS_12_FONT_ID, sx(renderer, 45), sy(renderer, 62), "正在读", true);
  drawTextRight(renderer, NOTOSANS_12_FONT_ID, sx(renderer, 508), sy(renderer, 66), "连续阅读 61 天");

  const int coverX = sx(renderer, 45), coverY = sy(renderer, 122);
  const int coverW = sx(renderer, 92), coverH = sy(renderer, 126);
  if (recentBooks_.empty()) {
    // 无最近书: 仍画占位框 + Logo + 提示, 保持 e39p1 首页骨架。
    renderer.drawRect(coverX, coverY, coverW, coverH, 2, true);
    // 作用: drawCoverLogo() 在占位封面框内居中缩画 e39p1 同款书标(空态也保留封面骨架)。
    drawCoverLogo(renderer, coverX, coverY, coverW, coverH, sx(renderer, 56));
    renderer.drawText(UI_12_FONT_ID, sx(renderer, 153), sy(renderer, 175), "暂无最近阅读", true);
  } else {
    const RecentBook& book = recentBooks_[0];
    // 作用: drawRect() 画封面占位框; lineWidth=2 与截图粗边框一致。
    renderer.drawRect(coverX, coverY, coverW, coverH, 2, true);
    // 作用: drawCoverLogo() 参考 e39p1 原首页无封面分支, 在框内居中缩画 Logo100(100->56px)。
    drawCoverLogo(renderer, coverX, coverY, coverW, coverH, sx(renderer, 56));
    // 作用: truncatedText() 按可用宽度截断书名, 避免盖住右侧进度。
    // [2026-11-17] 用户要求"正在读"里的图书标题用 14pt: 显式 NOTOSANS_14_FONT_ID,
    // preview 下中文走 SD 14pt(无卡回落 flash 14pt), 不缺字。
    const std::string title =
        renderer.truncatedText(NOTOSANS_14_FONT_ID, book.title.c_str(), sx(renderer, 350));
    renderer.drawText(NOTOSANS_14_FONT_ID, sx(renderer, 153), sy(renderer, 128), title.c_str(), true);

    renderer.drawText(UI_12_FONT_ID, sx(renderer, 153), sy(renderer, 210), "阅读进度", true);
    char pct[8];
    formatProgress(book.progress, pct, sizeof(pct));
    drawTextRight(renderer, UI_12_FONT_ID, sx(renderer, 508), sy(renderer, 210), pct);

    // 进度条 3px -> 8px(用户反馈太小); [2026-11-17] 再下移 10px(235->245), 与"阅读进度"文字拉开间隙。
    const int barX = sx(renderer, 153), barY = sy(renderer, 245), barW = sx(renderer, 355), barH = sy(renderer, 8);
    // 作用: drawRect() 画进度槽; fillRect() 画已读部分(百分比来自 RECENT_BOOKS.progress)。
    renderer.drawRect(barX, barY, barW, barH, true);
    int pctValue = book.progress;
    if (pctValue < 0) pctValue = 0;
    if (pctValue > 100) pctValue = 100;
    renderer.fillRect(barX, barY, barW * pctValue / 100, barH, true);
  }

  // [2026-11-17] 时钟图标已去掉(用户要求); 左侧文字起点从 x=70 回到 x=45, 腾出的宽度给文案。
  // 时长文案: recent.json 没有"已读时长"字段, 按用户要求固定写截图文字。
  // 实机出现"…分钟继续阅读"挤在一起: 按右侧标签实测宽度给左侧留硬上限, 保证不重叠。
  const char* const kResume = "继续阅读";
  const int resumeW = renderer.getTextWidth(NOTOSANS_12_FONT_ID, kResume);
  const int resumeX = sx(renderer, 508) - resumeW;
  const int leftMaxW = resumeX - sx(renderer, 45) - sx(renderer, 10);
  const std::string spent =
      renderer.truncatedText(NOTOSANS_12_FONT_ID, "本书已读 12 小时 02 分钟", leftMaxW);
  renderer.drawText(NOTOSANS_12_FONT_ID, sx(renderer, 45), sy(renderer, 277), spent.c_str(), true);
  renderer.drawText(NOTOSANS_12_FONT_ID, resumeX, sy(renderer, 277), kResume, true);

  // 分隔线: 截图在功能按钮上方。
  renderer.drawLine(sx(renderer, 44), sy(renderer, 314), sx(renderer, 508), sy(renderer, 314), true);
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::drawMenuButtons
// 【作用】画一行四个圆角按钮(书籍/文件夹/云端/设置), 选中时外扩一圈细框。
// 【入参】无。【返回值】无。
// ---------------------------------------------------------------------------
void HomePreviewActivity::drawMenuButtons() {
  // [2026-11-17] 换成 e39p1 原首页那套 96px 抗锯齿图标(LyraTheme::iconForName 的 size==96 分支):
  //   Book / Folder / Transfer(原首页 Cloud 也用 Transfer) / Settings。
  static const uint8_t* const icons[4] = {BookIcon96, FolderIcon96, TransferIcon96, SettingsIcon96};
  static const char* const labels[4] = {"书籍", "文件夹", "云端", "设置"};
  constexpr int kIconSrcSize = 96;

  for (int i = 0; i < 4; ++i) {
    const Rect r = slotRect(i + 1);
    // 作用: drawRoundedRect() 画按钮外框; selectionVisible_ 为 false 时首屏不带选中框(对齐截图)。
    renderer.drawRoundedRect(r.x, r.y, r.width, r.height, 1, sy(renderer, 12), true);
    if (selectionVisible_ && selectorIndex_ == i + 1) {
      renderer.drawRoundedRect(r.x - 2, r.y - 2, r.width + 4, r.height + 4, 1, sy(renderer, 14), true);
    }

    // 图标 32 -> 64px: 用 e39p1 的 96px 原生位图最近邻缩到 64, 比旧 32px 明显放大一圈。
    const int iconSize = sx(renderer, 64);
    const int iconX = r.x + (r.width - iconSize) / 2;
    const int iconY = r.y + sy(renderer, 10);
    // 作用: drawScaled1BitBitmap() 逐像素把 96px 1bpp 图标缩放到 64px, 保持与 drawIcon 相同的方向映射。
    drawScaled1BitBitmap(renderer, icons[i], iconX, iconY, kIconSrcSize, iconSize);

    // 文字 12pt(NOTOSANS_12_FONT_ID): preview 已放开 12pt 钳位, 中文走 SD 12pt, 无卡回落 flash 14pt。
    // 图文间距从 22px 收到 2px; 按钮高度 103->116, 文字到底边框的余量比旧版多 ~10px。
    const int labelY = iconY + iconSize + sy(renderer, 2);
    drawTextRight(renderer, NOTOSANS_12_FONT_ID,
                  r.x + (r.width + renderer.getTextWidth(NOTOSANS_12_FONT_ID, labels[i])) / 2, labelY, labels[i]);
  }
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::drawRecentSection
// 【作用】画"最近阅读"标题 + 两本缩小占位封面 + 封线下方的书名 + 进度条 + 底部分隔线。
// 【入参】无。【返回值】无。
// ---------------------------------------------------------------------------
void HomePreviewActivity::drawRecentSection() {
  renderer.drawText(UI_12_FONT_ID, sx(renderer, 45), sy(renderer, 486), "最近阅读", true);

  const int count = std::min(2, static_cast<int>(recentBooks_.size()));
  if (count == 0) {
    renderer.drawText(UI_12_FONT_ID, sx(renderer, 45), sy(renderer, 560), "暂无最近阅读", true);
  }
  for (int i = 0; i < count; ++i) {
    const int x = sx(renderer, 45 + i * 106);
    const int y = sy(renderer, 523);
    // [2026-11-17] 封面预览 92x126 -> 76x104(用户反馈偏大)。
    const int w = sx(renderer, 76);
    const int h = sy(renderer, 104);
    // 作用: drawRect() 画占位封面框(截图就是空框, 不解码真实封面)。
    renderer.drawRect(x, y, w, h, 2, true);
    // 作用: drawCoverLogo() 在每本最近阅读的占位封面框内居中缩画 e39p1 同款 Logo100(100->44px)。
    drawCoverLogo(renderer, x, y, w, h, sx(renderer, 44));
    if (selectionVisible_ && selectorIndex_ == i + 5) {
      renderer.drawRect(x - 2, y - 2, w + 4, h + 4, 1, true);
    }

    // [2026-11-17] 去掉"已读 N%"文字, 进度条上方改书名(数据来自 RECENT_BOOKS.title)。
    // 用户要求书名 14pt 且至少显示两个字: recentCardTitle() 在像素截断后补最低两字保证。
    // maxW=100(略宽于 76px 封面): 两卡间距 30px, 文字居中外溢 12px/侧也不会互相压到。
    const std::string name = recentCardTitle(renderer, recentBooks_[i].title, sx(renderer, 100));
    const int nameW = renderer.getTextWidth(NOTOSANS_14_FONT_ID, name.c_str());
    renderer.drawText(NOTOSANS_14_FONT_ID, x + (w - nameW) / 2, y + h + sy(renderer, 2), name.c_str(), true);

    // 进度条保留(6px); [2026-11-17] 再下移 6px(667->673), 与书名拉开间隙。
    const int barY = sy(renderer, 673), barW = w, barH = sy(renderer, 6);
    renderer.drawRect(x, barY, barW, barH, true);
    int pctValue = recentBooks_[i].progress;
    if (pctValue < 0) pctValue = 0;
    if (pctValue > 100) pctValue = 100;
    renderer.fillRect(x, barY, barW * pctValue / 100, barH, true);
  }

  renderer.drawLine(sx(renderer, 44), sy(renderer, 710), sx(renderer, 508), sy(renderer, 710), true);
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::render
// 【作用】整页重绘: 电池 → 正在读 → 四按钮 → 最近阅读 → 底部标签, 最后推屏。
// 【入参】RenderLock&& 渲染锁(由框架保证 render 期间帧缓冲独占)。【返回值】无。
// ---------------------------------------------------------------------------
void HomePreviewActivity::render(RenderLock&&) {
  // 作用: clearScreen() 清帧缓冲为白底。
  renderer.clearScreen();

  drawBattery();
  drawCurrentBook();
  drawMenuButtons();
  drawRecentSection();

  // 作用: drawButtonHints() 按主题坐标画底部四个标签; 预览页固定中文, 与截图一致。
  GUI.drawButtonHints(renderer, "继续", "选择", "左", "右");

#ifdef FLASH_SOFT_DU
  // 与原首页同款骨架帧抑制: SD 未挂且未放弃时不上屏, 避免按键帧拿空数据做差分整屏刷白。
  if (!Storage.ready() && !s_sdPollGaveUp) return;
#endif
  // 作用: displayBuffer() 把帧缓冲推到墨水屏并等待刷新完成。
  renderer.displayBuffer();

  if (!firstRenderDone_) {
    firstRenderDone_ = true;
    requestUpdate();
  }
}

// ---------------------------------------------------------------------------
// HomePreviewActivity::resetPersistedSelection
// 【作用】保留 main.cpp 调用的静态接口(签名与 HomeActivity 一致); 预览页不持久化选择项, 空实现。
// 【入参】无。【返回值】无。
// ---------------------------------------------------------------------------
void HomePreviewActivity::resetPersistedSelection() {
  // 预览首页的 selectorIndex_ 是实例成员, 每次 onEnter 都从默认值开始, 无需清 NVS。
}

#endif  // E39P1_PREVIEW_HOME
