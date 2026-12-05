#include "EpubReaderFootnotesActivity.h"

#include <GfxRenderer.h>
#include <HalDisplay.h>  // 全局 display: onEnter/onExit 设置白刷周期(setWhiteFlashPeriod)
#include <I18n.h>

#include <algorithm>

#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"

void EpubReaderFootnotesActivity::onEnter() {
  Activity::onEnter();
  // [2026-11-07 用户指令] 脚注页保持白刷(同菜单/选章页): period=1000000 = 计数永远达不到 →
  //   本页每次刷新都走 LUT_SOFT 白闪。返回阅读器时在 onExit 恢复阅读器周期(0 = 翻页黑刷)。
  // 作用: display.setWhiteFlashPeriod(1000000) —— 设置 baseless 降级分支的白刷周期。
  display.setWhiteFlashPeriod(1000000);
  selectedIndex = 0;
  requestUpdate();
}

void EpubReaderFootnotesActivity::onExit() {
  // [2026-11-07 用户指令] 恢复阅读器的翻页黑闪周期(period=0 = 每帧 LUT_GC 黑闪), 见 onEnter 注释。
  display.setWhiteFlashPeriod(0);
  Activity::onExit();
}

void EpubReaderFootnotesActivity::loop() {
  auto selectFootnote = [this] {
    if (selectedIndex >= 0 && selectedIndex < static_cast<int>(footnotes.size())) {
      setResult(FootnoteResult{footnotes[selectedIndex].href});
      finish();
    }
  };

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    ActivityResult result;
    result.isCancelled = true;
    setResult(std::move(result));
    finish();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
      mappedInput.wasReleased(MappedInputManager::Button::Power)) {
    selectFootnote();
    return;
  }

  if (!footnotes.empty()) {
    const auto orientation = renderer.getOrientation();
    const bool isLandscapeCw = orientation == GfxRenderer::Orientation::LandscapeClockwise;
    const bool isLandscapeCcw = orientation == GfxRenderer::Orientation::LandscapeCounterClockwise;
    const bool isPortraitInverted = orientation == GfxRenderer::Orientation::PortraitInverted;
    const int hintGutterWidth = (isLandscapeCw || isLandscapeCcw) ? 30 : 0;
    const int contentX = isLandscapeCw ? hintGutterWidth : 0;
    const int contentWidth = renderer.getScreenWidth() - hintGutterWidth;
    const int contentY = isPortraitInverted ? 50 : 0;
    constexpr int lineHeight = 36;
    const int listTop = 60 + contentY;
    const int visibleCount = std::max(1, (renderer.getScreenHeight() - listTop) / lineHeight);
    int row = -1;
    const auto touch = mappedInput.rowTouch(row, listTop, lineHeight, visibleCount, contentX, contentX + contentWidth);
    if (touch != MappedInputManager::RowTouch::None) {
      const int touched = scrollOffset + row;
      if (touched >= 0 && touched < static_cast<int>(footnotes.size())) {
        if (touch == MappedInputManager::RowTouch::Down) {
          if (selectedIndex != touched) {
            selectedIndex = touched;
            requestUpdate();
          }
        } else {
          selectedIndex = touched;
          selectFootnote();
        }
        return;
      }
    }

    const auto swipe = mappedInput.wasSwipe();
    if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
      const bool forward = (swipe == MappedInputManager::SwipeDir::Up);
      // [2026-11-14 e39p1_touch] 滑动只滚【显示窗口】, selectedIndex 保持原项不动
      //   (与设置页等分页列表同语义)。本界面是连续滚动而非整页翻页, 故直接冻结
      //   scrollOffset 而不用 turnListPage(); 保留原来"滑到底停住"的钳制语义。
      const int frozen = listScrollOffset(selectedIndex);
      const int current = (frozen >= 0) ? frozen : scrollOffset;
      const int maxOffset = std::max(0, static_cast<int>(footnotes.size()) - visibleCount);
      // 作用: setListScrollOffset() —— 冻结新显示起点; 选中项被 tap/按键改动后自动失效。
      const int next = forward ? std::min(maxOffset, current + visibleCount)
                               : std::max(0, current - visibleCount);
      setListScrollOffset(next, selectedIndex);
      scrollOffset = next;  // 本帧触摸命中换算与 render 用的同一个窗口起点
      requestUpdate();
      return;
    }
  }

  buttonNavigator.onNext([this] {
    if (!footnotes.empty()) {
      selectedIndex = (selectedIndex + 1) % footnotes.size();
      requestUpdate();
    }
  });

  buttonNavigator.onPrevious([this] {
    if (!footnotes.empty()) {
      selectedIndex = (selectedIndex - 1 + footnotes.size()) % footnotes.size();
      requestUpdate();
    }
  });
}

void EpubReaderFootnotesActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto pageWidth = renderer.getScreenWidth();
  const auto orientation = renderer.getOrientation();
  // Landscape orientation: reserve a horizontal gutter for button hints.
  const bool isLandscapeCw = orientation == GfxRenderer::Orientation::LandscapeClockwise;
  const bool isLandscapeCcw = orientation == GfxRenderer::Orientation::LandscapeCounterClockwise;
  // Inverted portrait: reserve vertical space for hints at the top.
  const bool isPortraitInverted = orientation == GfxRenderer::Orientation::PortraitInverted;
  const int hintGutterWidth = (isLandscapeCw || isLandscapeCcw) ? 30 : 0;
  // Landscape CW places hints on the left edge; CCW keeps them on the right.
  const int contentX = isLandscapeCw ? hintGutterWidth : 0;
  const int contentWidth = pageWidth - hintGutterWidth;
  const int hintGutterHeight = isPortraitInverted ? 50 : 0;
  const int contentY = hintGutterHeight;

  // Manual centering to honor content gutters.
  const int titleX =
      contentX + (contentWidth - renderer.getTextWidth(UI_12_FONT_ID, tr(STR_FOOTNOTES), EpdFontFamily::BOLD)) / 2;
  renderer.drawText(UI_12_FONT_ID, titleX, 15 + contentY, tr(STR_FOOTNOTES), true, EpdFontFamily::BOLD);

  if (footnotes.empty()) {
    renderer.drawCenteredText(UI_12_FONT_ID, 90 + contentY, tr(STR_NO_FOOTNOTES));
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer();
    return;
  }

  constexpr int lineHeight = 36;
  const int screenWidth = renderer.getScreenWidth();
  const int marginLeft = contentX + 20;
  const int listTop = 60 + contentY;

  const int visibleCount = std::max(1, (renderer.getScreenHeight() - listTop) / lineHeight);
  // [2026-11-14 e39p1_touch] 视口冻结时保持滑动后的显示窗口, 不把窗口拉回选中项
  //   (于是这一屏没有高亮行 —— 用户要的"选项仍是原来那一项, 只是暂时看不见")。
  //   一旦 selectedIndex 被 tap / 方向键改动, listScrollOffset() 因 anchor 失配返回 -1,
  //   走下面两行旧同步逻辑, 窗口自动回到新选中项处。
  const int frozenOffset = listScrollOffset(selectedIndex);
  if (frozenOffset >= 0) {
    scrollOffset = frozenOffset;
  } else {
    if (selectedIndex < scrollOffset) scrollOffset = selectedIndex;
    if (selectedIndex >= scrollOffset + visibleCount) scrollOffset = selectedIndex - visibleCount + 1;
  }

  for (int i = scrollOffset; i < static_cast<int>(footnotes.size()) && i < scrollOffset + visibleCount; i++) {
    const int y = listTop + (i - scrollOffset) * lineHeight;
    const bool isSelected = (i == selectedIndex);

    if (isSelected) {
      renderer.fillRect(0, y, screenWidth, lineHeight, true);
    }

    // Show footnote number and abbreviated href
    std::string label = footnotes[i].number;
    if (label.empty()) {
      label = tr(STR_LINK);
    }
    renderer.drawText(UI_12_FONT_ID, marginLeft, y + 4, label.c_str(), !isSelected);
  }

  // [2026-11-14 e39p1_touch] 脚注列表 buttonNavigator.onNext/onPrevious 支持左右移动,
  //   补齐 Left/Right 提示词(空态分支在上方, 仍只显示 Back)。点提示词即触发对应导航键。
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}
