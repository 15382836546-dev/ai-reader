#include "LanguageSelectActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>

#include "CrossPointSettings.h"
#include "I18nKeys.h"
#include "MappedInputManager.h"
#include "fontIds.h"

// [2026-11-12 选中框内边距 +10·用户确认原型] 语言页专属度量(仅本页生效, 其它列表不变):
//   kLanguageRowHeight 40→64 —— CJK 14pt 行高≈40px 原本顶满 40px 框(上下内边距 0),
//     框 64px 后文字垂直居中, 上下各得 ~12px 呼吸;
//   kLanguageSelectionPad 8→18 —— 通过 drawList 新增的 selectionHPaddingOverride 参数传入,
//     左右内边距 +10。
namespace {
constexpr int kLanguageRowHeight = 64;
constexpr int kLanguageSelectionPad = 18;
}  // namespace

void LanguageSelectActivity::onEnter() {
  Activity::onEnter();

  // [2026-09-10] 只在 kSupportedLangs(EN/ZH)里找当前语言; 若上次选过被剔除的语言
  //   (理论上不会发生, 这里兜底保护), 回退到 EN(0)。
  const auto currentLang = static_cast<uint8_t>(I18N.getLanguage());
  selectedIndex = 0;
  for (uint8_t i = 0; i < totalItems; i++) {
    if (static_cast<uint8_t>(kSupportedLangs[i]) == currentLang) {
      selectedIndex = i;
      break;
    }
  }

  requestUpdate();
}

void LanguageSelectActivity::onExit() { Activity::onExit(); }

void LanguageSelectActivity::loop() {
  auto activateSelected = [this] { handleSelection(); };

  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    onBack();
    return;
  }

  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    activateSelected();
    return;
  }

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight =
      renderer.getScreenHeight() - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing;
  // [2026-11-12 行高 64] 触摸命中不能走 Activity::handleListTouch —— 它按主题默认行高
  //   (Lyra listRowHeight=40px, MappedInputManager.cpp:171 getListRowStep)换算行号, 与本页
  //   drawList 的 64px 行高错位(触 40~64px 区间会把 row0 误判成 row1)。改用 rowTouch 按同款
  //   64px 步长自行映射: Down=仅选中不激活(与 handleListTouch 的 Consumed 同义), Tap=选中并激活。
  int touchedRow = -1;
  const auto touch = mappedInput.rowTouch(touchedRow, contentTop, kLanguageRowHeight, totalItems, 0,
                                          renderer.getScreenWidth());
  if (touch == MappedInputManager::RowTouch::Down) {
    if (touchedRow >= 0 && selectedIndex != touchedRow) {
      selectedIndex = touchedRow;
      requestUpdate();
    }
    return;  // Consumed
  }
  if (touch == MappedInputManager::RowTouch::Tap && touchedRow >= 0) {
    selectedIndex = touchedRow;
    activateSelected();
    return;
  }

  // [2026-11-12 行高 64] 分页步长同步: 不再用主题默认 40px 估算每页行数(仅影响左右键翻页,
  //   语言页仅 3 项实际不触发分页, 保持口径一致防将来加语言项后错位)。
  const int pageItems = contentHeight / kLanguageRowHeight;
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    // 作用: turnListPage() —— 只翻视口, selectedIndex 保持不变(滑动后原选中项不动)。
    turnListPage(static_cast<int>(selectedIndex), totalItems, pageItems, true);
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    // 作用: turnListPage() —— 只翻视口, selectedIndex 保持不变(滑动后原选中项不动)。
    turnListPage(static_cast<int>(selectedIndex), totalItems, pageItems, false);
    requestUpdate();
    return;
  }

  // Handle navigation
  buttonNavigator.onNextRelease([this] {
    selectedIndex = ButtonNavigator::nextIndex(static_cast<int>(selectedIndex), totalItems);
    requestUpdate();
  });

  buttonNavigator.onPreviousRelease([this] {
    selectedIndex = ButtonNavigator::previousIndex(static_cast<int>(selectedIndex), totalItems);
    requestUpdate();
  });

  buttonNavigator.onNextContinuous([this, pageItems] {
    selectedIndex = ButtonNavigator::nextPageIndex(static_cast<int>(selectedIndex), totalItems, pageItems);
    requestUpdate();
  });

  buttonNavigator.onPreviousContinuous([this, pageItems] {
    selectedIndex = ButtonNavigator::previousPageIndex(static_cast<int>(selectedIndex), totalItems, pageItems);
    requestUpdate();
  });
}

void LanguageSelectActivity::handleSelection() {
  const Language selected = kSupportedLangs[selectedIndex];

  {
    RenderLock lock(*this);
    I18N.setLanguage(selected);
  }

  SETTINGS.language = static_cast<uint8_t>(selected);
  SETTINGS.saveToFile();

  // Return to previous page
  onBack();
}

void LanguageSelectActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  auto metrics = UITheme::getInstance().getMetrics();

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_LANGUAGE));

  // Current language marker
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight = pageHeight - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing;
  const auto currentLang = static_cast<uint8_t>(I18N.getLanguage());
  GUI.drawList(
      renderer, Rect{0, contentTop, pageWidth, contentHeight}, totalItems, selectedIndex,
      [this](int index) { return I18N.getLanguageName(kSupportedLangs[index]); },
      nullptr, nullptr,
      [this, currentLang](int index) {
        return static_cast<uint8_t>(kSupportedLangs[index]) == currentLang ? tr(STR_SELECTED) : "";
      },
      true, nullptr, kLanguageRowHeight, -1, kLanguageSelectionPad,
      // [2026-11-12 标题字体钉死 14pt] CJK 整串回退恒为 flash 烘焙 14pt, 英文原走 UI_12(12pt)
      //   比中文小一档; 显式传 NOTOSANS_14 让两行同字号(不依赖行高≥60 的 useLargeFont 推断)。
      NOTOSANS_14_FONT_ID, listPageStartOverride(selectedIndex));

  // Button hints
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}
