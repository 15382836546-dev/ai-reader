#include "EpubReaderChapterSelectionActivity.h"

#include <GfxRenderer.h>
#include <HalDisplay.h>  // 全局 display: onEnter/onExit 设置白刷周期(setWhiteFlashPeriod)
#include <I18n.h>

#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"

int EpubReaderChapterSelectionActivity::getTotalItems() const { return epub->getTocItemsCount(); }

void EpubReaderChapterSelectionActivity::onEnter() {
  Activity::onEnter();
  // [2026-11-07 用户指令] 选章页保持白刷: period=1000000(传书屏同款) = 计数永远达不到 →
  //   本页每次刷新都走 LUT_SOFT 白闪, 不出现黑刷。返回阅读器时在 onExit 恢复阅读器周期
  //   (0 = 翻页黑刷), 否则白刷周期被本页的 1000000 永久覆盖。
  // 作用: display.setWhiteFlashPeriod(1000000) —— 设置 baseless 降级分支的白刷周期。
  display.setWhiteFlashPeriod(1000000);

  if (!epub) {
    return;
  }

  selectorIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
  if (selectorIndex == -1) {
    selectorIndex = 0;
  }

  // Trigger first update
  requestUpdate();
}

void EpubReaderChapterSelectionActivity::onExit() {
  // [2026-11-07 用户指令] 恢复阅读器的翻页黑闪周期(period=0 = 每帧 LUT_GC 黑闪), 见 onEnter 注释。
  display.setWhiteFlashPeriod(0);
  Activity::onExit();
}

void EpubReaderChapterSelectionActivity::loop() {
  // [2026-11-02] 选章列表行高 = 主题默认 listRowHeight + 10(仅本列表生效, 不改动全局 listRowHeight
  //   及其它 drawList 调用点); loop 翻页(pageItems) 与 render 绘制必须共用同一 rowH, 否则选中项与可见页错位。
  auto metrics = UITheme::getInstance().getMetrics();
  Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int contentTop = screen.y + metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight = screen.height - contentTop - metrics.verticalSpacing;
  const int rowHOverride = metrics.listRowHeight + 10;
  const int pageItems = contentHeight > rowHOverride ? contentHeight / rowHOverride : 1;
  const int totalItems = getTotalItems();

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    ActivityResult result;
    result.isCancelled = true;
    setResult(std::move(result));
    finish();
    return;
  }

  auto selectChapter = [this] {
    const auto tocItem = epub->getTocItem(selectorIndex);
    if (tocItem.spineIndex == -1) {
      ActivityResult result;
      result.isCancelled = true;
      setResult(std::move(result));
      finish();
    } else {
      // [2026-10-14] 选择章节后跳转需重新分页(章节运算), 大章节可能耗时数秒且屏幕冻结;
      //   先弹"加载中"提示框并等 e-ink 物理刷新完成, 用户立即看到反馈、不会误以为按键无响应。
      //   提示框自行刷屏(e-ink 持久显示), 阅读器随后在 render 内同步重建章节, 重建完才推新页。
      GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
      delay(400);  // 等 e-ink 物理刷新(BUSY ~0.4-0.9s), 保证提示框真实上屏后再进入阅读器阻塞重建
      setResult(ChapterResult{tocItem.spineIndex, tocItem.anchor});
      finish();
    }
  };

  switch (handleListTouch(selectorIndex, totalItems, contentTop, contentHeight, false)) {
    case ListTouchResult::Activated:
      selectChapter();
      return;
    case ListTouchResult::Consumed:
      return;
    case ListTouchResult::None:
      break;
  }

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    // 作用: turnListPage() —— 只翻视口, selectedIndex 保持不变(滑动后原选中项不动)。
    turnListPage(selectorIndex, totalItems, pageItems, true);
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    // 作用: turnListPage() —— 只翻视口, selectedIndex 保持不变(滑动后原选中项不动)。
    turnListPage(selectorIndex, totalItems, pageItems, false);
    requestUpdate();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    selectChapter();
  }

  buttonNavigator.onNextRelease([this, totalItems] {
    selectorIndex = ButtonNavigator::nextIndex(selectorIndex, totalItems);
    requestUpdate();
  });

  buttonNavigator.onPreviousRelease([this, totalItems] {
    selectorIndex = ButtonNavigator::previousIndex(selectorIndex, totalItems);
    requestUpdate();
  });

  buttonNavigator.onNextContinuous([this, totalItems, pageItems] {
    selectorIndex = ButtonNavigator::nextPageIndex(selectorIndex, totalItems, pageItems);
    requestUpdate();
  });

  buttonNavigator.onPreviousContinuous([this, totalItems, pageItems] {
    selectorIndex = ButtonNavigator::previousPageIndex(selectorIndex, totalItems, pageItems);
    requestUpdate();
  });
}

void EpubReaderChapterSelectionActivity::render(RenderLock&&) {
  renderer.clearScreen();

  auto metrics = UITheme::getInstance().getMetrics();
  Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);

  GUI.drawHeader(renderer, Rect{screen.x, screen.y + metrics.topPadding, screen.width, metrics.headerHeight},
                 tr(STR_SELECT_CHAPTER));

  const int contentTop = screen.y + metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight = screen.height - contentTop - metrics.verticalSpacing;
  // [2026-11-02] 选章列表行高 +10(与 loop 翻页共用同一 rowH), 仅本列表生效, 不改动全局 listRowHeight。
  const int rowHOverride = metrics.listRowHeight + 10;

  const int totalItems = getTotalItems();
  GUI.drawList(renderer, Rect{screen.x, contentTop, screen.width, contentHeight}, totalItems, selectorIndex,
               [this](int index) {
                 auto item = epub->getTocItem(index);
                 // [2026-09-16 修复] item.level 可能为 0(部分 EPUB 的 NCX/NAV 顶层项被解析为 0):
                 //   原 (item.level - 1) 在 level==0 时按 int 得 -1, *2 再隐式转 size_t 成 0xFFFFFFFE,
                 //   触发 std::string 构造抛 std::__throw_length_error → std::terminate() → abort() 重启。
                 //   按 1-based 语义钳制: level<=1 视为顶层(0 缩进), 仅 level>=2 才缩进, 彻底规避负值。
                 const int indentSpaces = (item.level > 1 ? static_cast<int>(item.level) - 1 : 0) * 2;
                 std::string indent(indentSpaces, ' ');
                 return indent + item.title;
               },
               nullptr, nullptr, nullptr, false, nullptr, rowHOverride, -1, -1, -1, listPageStartOverride(selectorIndex));

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}
