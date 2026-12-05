#include "RecentBooksPickerActivity.h"

#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <SdCardFont.h>  // [2026-12-01 取证补桩] sdFontDebug* —— 每帧绘制态字形 miss(SD 读)计数
#include <esp_heap_caps.h>  // [2026-12-01 字形预取] heap_caps_get_largest_free_block —— 预取前的堆闸门

#include <algorithm>
#include <memory>

#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "Logging.h"

// 列表布局常量(单位: px, Portrait 屏幕 552x768)。
// 与 SettingActivity::drawSettingsList 同款"选中=整行黑底圆角+白字反白"风格对齐, 仅内容改为"书名+作者"。
namespace {
constexpr int kRowH = 70;  // 行高: 在 SettingsActivity 60 基础上 +10, 拉开相邻 item 间距(14pt 主 + 副行), 触发 Lyra 14pt 大字号档。
constexpr int kSelectionRadius = 6;       // 选中行圆角(与 Settings/SyncApp 一致)。
constexpr int kContentSidePadding = 20;   // LyraMetrics::values.contentSidePadding
constexpr int kHPadInSelection = 8;       // LyraTheme 匿名 ns: hPaddingInSelection
constexpr int kScrollBarWidth = 4;        // LyraMetrics::values.scrollBarWidth
constexpr int kScrollBarRightOffset = 5;  // LyraMetrics::values.scrollBarRightOffset

// [2026-10-23 合并自 RecentBooksActivity] 长按阈值: 超过该时长(仍按住)即触发"从最近阅读中移除"。
constexpr unsigned long LONG_PRESS_MS = 1000;

// [2026-10-19] 【作用】把文件格式(扩展名)追加到显示标题尾部(用户要求, 与 RecentBooksActivity 同款)。
//   例: title="霍乱时期的爱情", path="/books/x.epub" → "霍乱时期的爱情.epub"。
//   扩展名取 path 最后一个 '.' 之后(含点), 统一小写; path 无扩展名/隐藏文件时原样返回 title。
//   [2026-11-11 双后缀修复] TXT/PDF 等无元数据书的 recent title = 完整文件名(已含扩展名,
//   RecentBooksStore.cpp:180 直接用 lastBookFileName 当 title)。此时 title 已以扩展名结尾,
//   不再追加 —— 避免 "西游记.txt" + ".txt" → "西游记.txt.txt"。
//   【入参】title —— recent.json 里的显示标题; path —— 书籍完整路径。
//   【返回值】拼好格式后缀的显示标题。
std::string titleWithFormat(const std::string& title, const std::string& path) {
  const size_t slash = path.find_last_of('/');
  const std::string filename = (slash == std::string::npos) ? path : path.substr(slash + 1);
  const size_t dot = filename.find_last_of('.');
  if (dot == std::string::npos || dot == 0 || dot + 1 >= filename.length()) {
    return title;
  }
  std::string ext = filename.substr(dot);  // 含点, 如 ".epub"
  for (auto& c : ext) {
    if (c >= 'A' && c <= 'Z') c += 32;  // 统一小写
  }
  // title 尾部与扩展名等长段做大小写不敏感比较, 相同则认为 title 已带格式后缀, 原样返回。
  if (title.length() >= ext.length()) {
    std::string tail = title.substr(title.length() - ext.length());
    for (auto& c : tail) {
      if (c >= 'A' && c <= 'Z') c += 32;
    }
    if (tail == ext) return title;
  }
  return title + ext;
}
}  // namespace

void RecentBooksPickerActivity::loadRecentBooks() {
  recentBooks = RECENT_BOOKS.getBooks();
}

void RecentBooksPickerActivity::onEnter() {
  Activity::onEnter();

  // 进入即清理一次已不在 SD 上的条目(与 RecentBooksActivity 同款守卫),
  // 保证列表里列出来的都是能真正打开的书。
  if (RECENT_BOOKS.pruneMissing()) {
    RECENT_BOOKS.saveToFile();
  }

  loadRecentBooks();

  selectorIndex = 0;
  // [2026-12-01 截断缓存扩展到本页] 真机 prof 实证: 本页 8 行长中文书名 trunc=467~472ms
  //   占画帧 88%(RBPP drawList prof), 与 SD 浏览页同病根(二分测宽逐字查 SD 字库, 无跨帧缓存)。
  //   开启与 SD 页同款生命周期: 懒分配 12 槽(largest>=12KB 闸门, 不过闸静默关闭), onExit 释放。
  renderer.setTruncCacheEnabled(true);
  requestUpdate();
}

void RecentBooksPickerActivity::onExit() {
  Activity::onExit();
  // [2026-12-01 截断缓存扩展到本页] 离开本页整块释放(堆归零), 与 SD 浏览页同一套规矩。
  renderer.setTruncCacheEnabled(false);
  // [2026-12-01 字形预取·按页生命周期] 用户拍板: 退出本页就把预取的字形缓存归还 ——
  //   与阅读器退出同款(持有 RenderLock 的 onExit 路径, 传 true 强制收割墓碑环, 消除 ~2s
  //   宽限期浮亏); 下次进页/翻页按需重新 prewarm。重置页号让下次进页必然重新预取。
  renderer.releaseSdCardFontCaches(true);
  prewarmedPageStart_ = -1;
  recentBooks.clear();
}

void RecentBooksPickerActivity::loop() {
  const int count = static_cast<int>(recentBooks.size());

  // 列表区几何(与 render() 的 listRect 同一公式): 触摸命中与翻页都按本列表自绘行高 kRowH 计算,
  //   不能用主题行高(getListRowStep, Lyra 40px)——两者不一致会导致命中行号与翻页页大小错位。
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int listTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int listHeight = renderer.getScreenHeight() - listTop - metrics.buttonHintsHeight - metrics.verticalSpacing * 2;
  const int pageItems = std::max(1, listHeight / kRowH);  // 与 drawRecentBooksList 的分页算法一致

  // 空列表: 仅 Back 有效(回到首页), Confirm 无意义直接忽略。
  if (count == 0) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      onGoHome();
    }
    return;
  }

  // [2026-10-23 合并自 RecentBooksActivity] 长按已触发时吞掉输入, 直到 Confirm 物理松开:
  //   避免"长按删除"松手那一下又被当成"打开本书"。
  if (longPressFired) {
    if (!mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
      longPressFired = false;
    }
    return;
  }

  // [2026-10-23 合并自 RecentBooksActivity] 长按 Confirm(≥LONG_PRESS_MS)于选中项:
  //   弹出确认框询问是否从最近阅读中移除(hold-to-act 范式, 同 FileBrowser 的长按操作菜单)。
  if (selectorIndex < static_cast<size_t>(count) &&
      mappedInput.isPressed(MappedInputManager::Button::Confirm) && mappedInput.getHeldTime() >= LONG_PRESS_MS) {
    longPressFired = true;
    LOG_DBG("RBPP", "Long press on recent book: %s", recentBooks[selectorIndex].path.c_str());
    promptRemoveBook(recentBooks[selectorIndex].path, recentBooks[selectorIndex].title);
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (selectorIndex < static_cast<size_t>(count)) {
      LOG_DBG("RBPP", "Selected recent book: %s", recentBooks[selectorIndex].path.c_str());
      // [2026-10-23] 标记来源 = 最近阅读选择器(本界面, 首页 "Book" 按钮弹出): 阅读器 Back /
      //   静默重启后回本界面(整行黑底反白样式)。
      onSelectBook(recentBooks[selectorIndex].path, ReaderOrigin::RecentBooks);
      return;
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    onGoHome();
  }

  // [2026-10-23 合并自 RecentBooksActivity] 触摸命中: 点选/点开。
  //   不用 Activity::handleListTouch —— 它按**主题行高**(Lyra 40px)换算, 而本列表自绘行高为
  //   kRowH(70px), 两者不一致会导致命中行号偏移; 这里用 MappedInputManager::rowTouch 直接
  //   传入本列表的行高。x 范围取整屏宽(与 drawRecentBooksList 的整行绘制一致)。
  {
    const int pageStartIndex = listPageStart(static_cast<int>(selectorIndex), pageItems);
    int touched = -1;
    const auto hit = mappedInput.rowTouch(touched, listTop, kRowH, pageItems, 0, renderer.getScreenWidth(), kRowH);
    if (hit != MappedInputManager::RowTouch::None && touched >= 0 && pageStartIndex + touched < count) {
      selectorIndex = static_cast<size_t>(pageStartIndex + touched);
      if (hit == MappedInputManager::RowTouch::Tap) {
        LOG_DBG("RBPP", "Tapped recent book: %s", recentBooks[selectorIndex].path.c_str());
        onSelectBook(recentBooks[selectorIndex].path, ReaderOrigin::RecentBooks);
        return;
      }
      requestUpdate();
      return;
    }
  }

  // 上下/左右方向键与滑动翻选项(含分页)。pageItems 用本列表行高算出的每页项数(与绘制一致)。
  const int listSize = count;
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    // 作用: turnListPage() —— 只翻视口, selectedIndex 保持不变(滑动后原选中项不动)。
    turnListPage(static_cast<int>(selectorIndex), listSize, pageItems, true);
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    // 作用: turnListPage() —— 只翻视口, selectedIndex 保持不变(滑动后原选中项不动)。
    turnListPage(static_cast<int>(selectorIndex), listSize, pageItems, false);
    requestUpdate();
    return;
  }

  buttonNavigator.onNextRelease([this, listSize] {
    selectorIndex = ButtonNavigator::nextIndex(static_cast<int>(selectorIndex), listSize);
    requestUpdate();
  });

  buttonNavigator.onPreviousRelease([this, listSize] {
    selectorIndex = ButtonNavigator::previousIndex(static_cast<int>(selectorIndex), listSize);
    requestUpdate();
  });

  buttonNavigator.onNextContinuous([this, listSize, pageItems] {
    selectorIndex = ButtonNavigator::nextPageIndex(static_cast<int>(selectorIndex), listSize, pageItems);
    requestUpdate();
  });

  buttonNavigator.onPreviousContinuous([this, listSize, pageItems] {
    selectorIndex = ButtonNavigator::previousPageIndex(static_cast<int>(selectorIndex), listSize, pageItems);
    requestUpdate();
  });
}

// [2026-10-23 合并自 RecentBooksActivity] 弹出确认框询问是否把该书从最近阅读中移除。
//   确认后 RECENT_BOOKS.removeByPath() + 重新加载列表; 选中项越界时回落到列表末项。
void RecentBooksPickerActivity::promptRemoveBook(const std::string& path, const std::string& title) {
  auto handler = [this, path](const ActivityResult& res) {
    if (res.isCancelled) {
      LOG_DBG("RBPP", "Remove from recents cancelled");
      return;
    }
    if (RECENT_BOOKS.removeByPath(path)) {
      LOG_DBG("RBPP", "Removed from recents: %s", path.c_str());
      loadRecentBooks();
      if (recentBooks.empty()) {
        selectorIndex = 0;
      } else if (selectorIndex >= recentBooks.size()) {
        selectorIndex = recentBooks.size() - 1;
      }
      requestUpdate(true);
    }
  };

  startActivityForResult(
      std::make_unique<ConfirmationActivity>(renderer, mappedInput, tr(STR_REMOVE_FROM_RECENTS), title),
      std::move(handler));
}

void RecentBooksPickerActivity::drawRecentBooksList(Rect rect, uint32_t* profTruncMs, uint32_t* profTextMs,
                                                    uint32_t* profOtherMs) {
  // 【作用】按 SettingActivity::drawSettingsList 的"选中/显示方式"绘制最近阅读列表:
  //   选中行 = 整行黑底圆角矩形 + 白字反白; 未选行 = 纯黑字、无边框。
  //   每行只显示书名(单行, NOTOSANS_14, 行内垂直居中); 作者副标题已于 2026-10-20 按用户要求移除。
  //   多页自动翻页 + 右侧滚动条(同 Settings)。
  // 【入参】rect —— 列表绘制区(已扣除 header / buttonHints / 上下间距), x=0、width=整屏宽。
  // 【返回值】无(直接绘制到 renderer)。
  const int titleFont = NOTOSANS_14_FONT_ID;
  const int titleLineH = renderer.getLineHeight(titleFont);

  // [2026-12-01 性能插桩] 三桶累计(trunc/text/other) + 总墙钟, 与 LyraTheme::drawList prof 同式。
  uint32_t profTruncAcc = 0, profTextAcc = 0, profOtherAcc = 0;
  const uint32_t profStartMs = millis();
  int rowsDrawn = 0;

  const int count = static_cast<int>(recentBooks.size());
  const int pageItems = (kRowH > 0) ? std::max(1, rect.height / kRowH) : 1;
  const int totalPages = (count + pageItems - 1) / pageItems;

  // 多页滚动条(与 Settings 完全一致)
  if (totalPages > 1 && count > 0) {
    const uint32_t t0 = millis();  // [2026-12-01 性能插桩] 计入 other 桶
    const int scrollAreaHeight = rect.height;
    const int scrollBarHeight = (scrollAreaHeight * pageItems) / std::max(1, count);
    const int currentPage = static_cast<int>(selectorIndex) / pageItems;
    const int scrollBarY = rect.y + ((scrollAreaHeight - scrollBarHeight) * currentPage) / std::max(1, totalPages - 1);
    const int scrollBarX = rect.x + rect.width - kScrollBarRightOffset;
    renderer.drawLine(scrollBarX, rect.y, scrollBarX, rect.y + scrollAreaHeight, true);
    renderer.fillRect(scrollBarX - kScrollBarWidth, scrollBarY, kScrollBarWidth, scrollBarHeight, true);
    profOtherAcc += millis() - t0;
  }

  const int contentWidth = rect.width - (totalPages > 1 ? (kScrollBarWidth + kScrollBarRightOffset) : 1);
  const int textX = rect.x + kContentSidePadding + kHPadInSelection;
  const int textWidth = contentWidth - kContentSidePadding * 2 - kHPadInSelection * 2;

  const int pageStartIndex = listPageStart(static_cast<int>(selectorIndex), pageItems);

  // [2026-12-01 字形预取·按页生命周期] 真机取证: 本页 8 行书名 ~320 字中 ~238 个已在 RAM mini
  //   区(UI-only 装载时预取, 开机堆紧被截断), 剩 82 个/帧逐字 onGlyphMiss 读 SD(~2.9ms/字) =
  //   text 桶 237ms(RBPP prof sdMiss=82 实证)。用户拍板语义: 只背当前屏、翻页重背、退出释放 ——
  //   页首变化(进页首帧/翻页)时对本页可见行整批 prewarm(SdCardFont 内部顺序 SD 读, 比逐字
  //   随机读高效), 替换上一批; 堆闸门 largest>=40KB, 不过闸跳过(维持现状只慢不崩)。
  //   放在绘制前: 本帧画字即命中新 mini。退出(onExit)走 releaseSdCardFontCaches(true) 整批归还。
  //   触发条件 = 页首变化 【或】 mini 位图区被外部释放(阅读器退出/空闲卸载清 mini, 而从书里
  //   弹栈返回本页不重跑 onEnter —— 此时必须重新预取, 否则整屏逐字 SD 读)。
  if (pageStartIndex != prewarmedPageStart_ || !renderer.sdFontRenderCachePresent()) {
    prewarmedPageStart_ = pageStartIndex;
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= 40u * 1024u) {
      std::string pageText;
      for (int i = pageStartIndex; i < count && i < pageStartIndex + pageItems; ++i) {
        pageText += titleWithFormat(recentBooks[i].title, recentBooks[i].path);
      }
      LOG_DBG("RBPP", "prewarm page glyphs: pageStart=%d chars=%u", pageStartIndex, (unsigned)pageText.size());
      renderer.prewarmFallbackFont(titleFont, pageText.c_str());
    } else {
      LOG_DBG("RBPP", "prewarm skipped: largest < 40KB");
    }
  }

  for (int i = pageStartIndex; i < count && i < pageStartIndex + pageItems; ++i) {
    const int itemY = rect.y + (i - pageStartIndex) * kRowH;
    const bool selected = (i == static_cast<int>(selectorIndex));
    rowsDrawn++;

    // 选中: 整行黑底圆角 + 白字(反白); 未选: 纯黑字无边框(与 SettingActivity::drawSettingsList 一致)
    if (selected) {
      const uint32_t t0 = millis();  // [2026-12-01 性能插桩] 计入 other 桶
      renderer.fillRoundedRect(0, itemY, rect.width, kRowH, kSelectionRadius, Color::Black);
      profOtherAcc += millis() - t0;
    }
    const bool ink = !selected;  // selected→白字(false); 未选→黑字(true)

    // [2026-10-19] 标题末尾追加文件格式(用户要求): 先拼 ".epub"/".txt"... 后缀再截断。
    const std::string titledWithExt = titleWithFormat(recentBooks[i].title, recentBooks[i].path);
    const uint32_t tTrunc = millis();  // [2026-12-01 性能插桩] trunc 桶
    const auto title = renderer.truncatedText(titleFont, titledWithExt.c_str(), textWidth);
    profTruncAcc += millis() - tTrunc;
    // [2026-10-20] 隐藏作者副标题(用户要求): 不再绘制作者行, 书名单行在行高内垂直居中。
    const int titleY = itemY + (kRowH - titleLineH) / 2;

    // 选中项: 整行黑底圆角 + 白字反白; 文字靠左(水平左对齐)、上下居中(与未选中项同一套坐标, 仅反白)。
    // 未选中项: 纯黑字、左对齐(与 SettingActivity 列表风格一致)。
    const uint32_t tText = millis();  // [2026-12-01 性能插桩] text 桶
    renderer.drawText(titleFont, textX, titleY, title.c_str(), ink);
    profTextAcc += millis() - tText;
  }

  const uint32_t profTotalMs = millis() - profStartMs;
  // [2026-12-01 性能插桩] 与 LyraTheme drawList prof 同格式, 便于跨页对照
  LOG_DBG("RBPP", "drawList prof: rows=%d trunc=%lums text=%lums other=%lums total=%lums", rowsDrawn, profTruncAcc,
          profTextAcc, profOtherAcc, profTotalMs);
  if (profTruncMs) *profTruncMs = profTruncAcc;
  if (profTextMs) *profTextMs = profTextAcc;
  if (profOtherMs) *profOtherMs = profOtherAcc;
}

void RecentBooksPickerActivity::render(RenderLock&&) {
  // 全屏 Activity(非覆盖式): 切换时框架已做全清, 这里首行再 clearScreen 双保险, 与 SettingActivity 一致。
  renderer.clearScreen();

  // [2026-12-01 性能插桩] render 总墙钟 + header/hints 桶(列表三桶由 drawRecentBooksList 上报)。
  //   同帧起点清零 SD 字形 miss 计数, 帧末读数进 prof 行 —— 用于验证 text 桶 250~318ms
  //   是否 = drawText 对 overflow ring 未命中的字形逐字 SD 读(~1-3ms/字)。
  sdFontDebugResetDrawGlyphMiss();
  uint32_t profHeaderMs = 0, profHintsMs = 0, profTruncMs = 0, profTextMs = 0, profOtherMs = 0;
  const uint32_t profRenderStartMs = millis();
  uint32_t t0 = millis();

  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int count = static_cast<int>(recentBooks.size());

  // 标题栏(与 SettingActivity 一致: GUI.drawHeader 顶部标题; 版本号仅在设置界面显示, 副标题置空)。
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_MENU_RECENT_BOOKS),
                 nullptr);
  profHeaderMs = millis() - t0;

  // 列表区(与 SettingActivity 同布局: header 下、buttonHints 上)。
  const Rect listRect = Rect{0, metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing, pageWidth,
                             pageHeight - (metrics.topPadding + metrics.headerHeight + metrics.buttonHintsHeight +
                                           metrics.verticalSpacing * 2)};

  if (count == 0) {
    // 空列表: 居中提示"暂无最近阅读"(与 RecentBooksActivity 空态一致)。
    renderer.drawCenteredText(UI_12_FONT_ID, listRect.y + listRect.height / 2, tr(STR_NO_RECENT_BOOKS));
  } else {
    drawRecentBooksList(listRect, &profTruncMs, &profTextMs, &profOtherMs);
  }

  // 底部标准按键提示(与 SettingActivity 一致: Back=Home, Confirm=Open)。
  const auto labels = mappedInput.mapLabels(tr(STR_HOME), tr(STR_OPEN), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  t0 = millis();
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  profHintsMs = millis() - t0;

  renderer.displayBuffer();
  // [2026-12-01 性能插桩] 与 GFX Time 对得上: total ≈ header+hints+列表三桶 (+clearScreen 等零头);
  //   sdMiss = 本帧绘制态字形 SD 读次数(ring 8 槽未命中才计)。
  LOG_DBG("RBPP", "render prof: header=%lums hints=%lums trunc=%lums text=%lums listOther=%lums sdMiss=%u total=%lums",
          profHeaderMs, profHintsMs, profTruncMs, profTextMs, profOtherMs,
          (unsigned)sdFontDebugGetDrawGlyphMiss(), millis() - profRenderStartMs);
}
