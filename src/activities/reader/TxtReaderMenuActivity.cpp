// TxtReaderMenuActivity.cpp —— TXT 阅读器菜单(截图同款: 三列统计 + 自绘列表)
//
// 本文件引入的头文件及其提供的【宏 / 类型 / 函数】:
//   "TxtReaderMenuActivity.h" —— 本 Activity 声明(MenuAction / MenuItem / buildMenuItems) / PageJumpPopup 成员
//   <GfxRenderer.h>          —— GfxRenderer(drawText/drawLine/fillRoundedRect/truncatedText/
//                           getTextWidth/getScreenWidth/getLineHeight); Color::Black/White
//   <I18n.h>                —— I18N / tr() / StrId
//   <EpdFontFamily.h>       —— EpdFontFamily::REGULAR/BOLD(getTextWidth/drawText 的字形风格参数)
//   <functional>            —— std::function(drawMenuList 的值回调类型)
//   "MappedInputManager.h"   —— MappedInputManager(Button / wasReleased / wasSwipe)
//   "activities/ActivityResult.h" —— MenuResult / PageResult(回传菜单选择或跳转页码)
//   "components/UITheme.h"   —— GUI(drawButtonHints)、UITheme::getInstance().getMetrics()/getScreenSafeArea()
//   "fontIds.h"              —— NOTOSANS_14/16_FONT_ID、UI_12_FONT_ID

#include "TxtReaderMenuActivity.h"

#include <CrossPointSettings.h>
#include <GfxRenderer.h>
#include <HalShakeSensor.h>
#include <I18n.h>

#include <functional>

#include "MappedInputManager.h"
#include "activities/ActivityResult.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "uiTypography.h"  // [2026-11-26] kUiTitleFontId: 界面标题统一槽(唯一字号档)

namespace {

// 【作用】把累计秒数格式化成 "XhMMm"(如 61s → "0h01m", 3661s → "1h01m")。
// 【入参】seconds —— 累计阅读秒数(本书已存 + 本次会话)。
// 【返回值】std::string —— 形如 "0h01m" 的时长串。
std::string formatDuration(uint32_t seconds) {
  const uint32_t h = seconds / 3600;
  const uint32_t m = (seconds % 3600) / 60;
  char buf[16];
  snprintf(buf, sizeof(buf), "%uh%02um", h, m);
  return std::string(buf);
}

// 【作用】把三列统计文字按"标签在上、数值在下"的方式居中到屏幕的三个等分区域。
// 【入参】r/labelY/valueY/fontId/l0~l2/v0~v2 —— 绘制目标、标签行/数值行顶边、字号、三栏标签与数值。
// 【返回值】无(直接绘制)。
void drawThreeColumnLabelsAndValues(GfxRenderer& r, int labelY, int valueY, int fontId, const std::string& l0,
                                    const std::string& l1, const std::string& l2, const std::string& v0,
                                    const std::string& v1, const std::string& v2) {
  const int colW = r.getScreenWidth() / 3;
  auto center = [&](const std::string& s, int col, int y) {
    const int tw = r.getTextWidth(fontId, s.c_str(), EpdFontFamily::REGULAR);
    int x = col * colW + (colW - tw) / 2;
    if (x < 0) x = 0;
    r.drawText(fontId, x, y, s.c_str());
  };
  center(l0, 0, labelY);
  center(l1, 1, labelY);
  center(l2, 2, labelY);
  center(v0, 0, valueY);
  center(v1, 1, valueY);
  center(v2, 2, valueY);
}

// 菜单列表行距附加量: [2026-10-30 用户需求] "功能列表向下间距调大 10" —— 每行步距在主题行高
//   (LyraMetrics::listRowHeight)基础上额外 +10px。绘制(drawMenuList)与触摸命中(loop 的 rowTouch)
//   必须共用同一 pitch, 否则"画在哪、摸哪"错位; 因此不能再走 Activity::handleListTouch(它固定按
//   主题行高换算, 见 MappedInputManager.cpp:171 getListRowStep), 改用 rowTouch 直传步距。
constexpr int kMenuItemRowGap = 10;

// 菜单选中框高度加高量: [2026-10-30 用户需求] "选中框高度调高一点"(与 EPUB 菜单同款) —— 高亮圆角
//   黑框在主题行高(LyraMetrics::listRowHeight)基础上额外 +8px。行步距(rowPitch)随行框同步 +8,
//   保持框间 10px 空隙不变; 绘制(drawMenuList)与触摸命中(loop 的 rowTouch 单行命中高)共用同一值。
constexpr int kMenuItemRowHeightBoost = 8;

// 菜单自绘布局参数: 标题/统计/分隔线/菜单区的顶边与字号统一从这里算出,
// render() 与 loop() 共用, 保证绘制与触摸命中完全一致。
struct MenuGeometry {
  int titleY;       // 书名副标题顶边(标题用 drawText, y 即字框顶边)
  int statsLabelY;  // 统计标签行顶边
  int statsValueY;  // 统计数值行顶边
  int separatorY;   // 分隔线 y
  int menuTop;      // 菜单第一项顶边
  int menuHeight;   // 菜单区可用高度
  int rowPitch;     // [2026-10-30] 菜单行步距 = 主题行高 + kMenuItemRowGap; 绘制与触摸共用同一值
  int titleFont;
  int statFont;
  int menuFont;
};

MenuGeometry computeMenuGeometry(GfxRenderer& renderer, const ThemeMetrics& metrics, const Rect& screen) {
  MenuGeometry g;
  g.titleFont = kUiTitleFontId;  // [2026-11-26 统一标题槽] uiTypography.h kUiTitleFontId, 改一处即全局生效
  g.statFont = UI_12_FONT_ID;
  g.menuFont = NOTOSANS_14_FONT_ID;

  g.titleY = screen.y + metrics.topPadding + 10;
  g.statsLabelY = g.titleY + renderer.getLineHeight(g.titleFont) + metrics.verticalSpacing;
  // 统计"标签行↔数值行"的间距: 原为 4, 用户反馈"标题与时间挨太近" → 加 10 变成 14。
  // 三列(时长/全本/页码)共用这两行顶边, 故一处调整即三列同步生效。
  g.statsValueY = g.statsLabelY + renderer.getLineHeight(g.statFont) + 14;
  g.separatorY = g.statsValueY + renderer.getLineHeight(g.statFont) + metrics.verticalSpacing;
  g.menuTop = g.separatorY + 1 + metrics.verticalSpacing;
  g.menuHeight = screen.y + screen.height - g.menuTop - metrics.verticalSpacing;
  // 行步距 = 加高后的行框(主题行高+8) + 额外向下间距(+10); 绘制与触摸命中共用。
  g.rowPitch = metrics.listRowHeight + kMenuItemRowHeightBoost + kMenuItemRowGap;
  return g;
}

// 【作用】自绘 TXT 菜单列表, 选中项为圆角黑底反白(参考截图样式), 未选中为黑字白底;
//   有右侧值时(自动翻页/行距/方向/深色)在右端绘制当前值。
// 【入参】renderer/screen/metrics/geo/items/selectedIndex/getValue —— 绘制目标、安全区、主题度量、
//        布局参数、菜单项、选中索引、以及"按动作取右侧值文案"的回调。
// 【返回值】无(直接绘制)。
void drawMenuList(GfxRenderer& renderer, const Rect& screen, const ThemeMetrics& metrics, const MenuGeometry& geo,
                  const std::vector<TxtReaderMenuActivity::MenuItem>& items, int selectedIndex,
                  const std::function<const char*(TxtReaderMenuActivity::MenuAction)>& getValue) {
  constexpr int kItemHPadding = 8;   // 文字相对项框的左右内边距, 与 LyraTheme 保持一致。
  constexpr int kCornerRadius = 12;  // 与工程其它圆角组件同一半径。
  // [2026-10-30 用户需求] 选中框(高亮圆角框)高度 = 主题行高 + 8; 行间空隙仍由 rowPitch 保持 10px。
  const int rowH = metrics.listRowHeight + kMenuItemRowHeightBoost;
  const int itemW = screen.width - 2 * metrics.contentSidePadding;
  const int itemX = screen.x + metrics.contentSidePadding;
  const int lineH = renderer.getLineHeight(geo.menuFont);
  const int textYOffset = (rowH - lineH) / 2;  // 文字在行内垂直居中

  for (size_t i = 0; i < items.size(); ++i) {
    // [2026-10-30] 行步距改用 geo.rowPitch(行高+10): 相邻行之间多出 10px 空隙, 行框本身仍 rowH 高。
    const int itemY = geo.menuTop + static_cast<int>(i) * geo.rowPitch;
    const bool selected = (static_cast<int>(i) == selectedIndex);

    if (selected) {
      // 作用: fillRoundedRect(x,y,w,h,radius,color) —— 用指定颜色填充圆角矩形。
      //   参数: x/y/w/h=矩形位置尺寸; radius=圆角半径; color=填充色(Black=黑底)。
      renderer.fillRoundedRect(itemX, itemY, itemW, rowH, kCornerRadius, Color::Black);
    }

    const bool blackInk = !selected;
    const char* label = I18N.get(items[i].labelId);
    const int textY = itemY + textYOffset;
    renderer.drawText(geo.menuFont, itemX + kItemHPadding, textY, label, blackInk, EpdFontFamily::REGULAR);

    // 右侧值: 自动翻页/行距/方向/深色 显示当前选择(选中态反白)。
    const char* value = getValue(items[i].action);
    if (value && value[0] != '\0') {
      const int valueW = renderer.getTextWidth(geo.menuFont, value, EpdFontFamily::REGULAR);
      const int valueX = itemX + itemW - kItemHPadding - valueW;
      renderer.drawText(geo.menuFont, valueX, textY, value, blackInk, EpdFontFamily::REGULAR);
    }
  }
}

}  // namespace

TxtReaderMenuActivity::TxtReaderMenuActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                           const std::string& title, const uint32_t readingSeconds,
                                           const int bookProgressPercent, const int currentPage, const int totalPages,
                                           const uint8_t currentOrientation, const uint8_t currentAutoTurnOption,
                                           const uint8_t currentDarkMode, const uint8_t currentLineSpacing,
                                           const bool pageCountEstimated)
    : Activity("TxtReaderMenu", renderer, mappedInput),
      menuItems(buildMenuItems()),
      title(title),
      readingSeconds(readingSeconds),
      bookProgressPercent(bookProgressPercent),
      currentPage(currentPage),
      totalPages(totalPages),
      pageCountEstimated_(pageCountEstimated),
      pendingOrientation(currentOrientation),
      selectedAutoTurnOption(currentAutoTurnOption),
      selectedDarkMode(currentDarkMode),
      selectedLineSpacing(currentLineSpacing) {}

std::vector<TxtReaderMenuActivity::MenuItem> TxtReaderMenuActivity::buildMenuItems() {
  std::vector<MenuItem> items;
  items.reserve(8);
  // 顺序与截图语义一致: 自动翻页 / 书签 / 跳转 / 重建索引 / 行距段距 / 深色 / 阅读方向 / 退出阅读
  items.push_back({MenuAction::AUTO_PAGE_TURN, StrId::STR_AUTO_PAGE_TURN});
  // 晃动翻页: 仅 e39p1(板载 MXC6655XA)显示; 默认开, 在阅读菜单内确认键切换。
  if (halShakeSensor.isSupported()) {
    items.push_back({MenuAction::SHAKE_PAGE_TURN, StrId::STR_SHAKE_PAGE_TURN});
  }
  items.push_back({MenuAction::BOOKMARKS, StrId::STR_BOOKMARKS});
#ifndef E39P1_JLX
  // [E39P1_JLX] env:e39p1_jlx(-DE39P1_JLX=1)隐藏"Go To/跳转"入口(用户要求); 其它 env 不变。
  //   仅摘掉菜单项, MenuAction::GO_TO 枚举与阅读器侧处理分支保留 —— 恢复入口删掉本守卫即可。
  items.push_back({MenuAction::GO_TO, StrId::STR_GO_TO});
#endif
  // [2026-10-30] 隐藏"重建索引"(用户要求): TXT 索引现按需自动续建(TxtReaderActivity 翻页守卫
  //   eofReached_ 修复后未到 EOF 会继续建页), 菜单无需再暴露手动重建入口。
  //   MenuAction::REBUILD_INDEX 及阅读器侧处理分支保留, 恢复入口只需取消下面这行注释。
  // items.push_back({MenuAction::REBUILD_INDEX, StrId::STR_REBUILD_INDEX});
  // [2026-10-29] 隐藏"额外段落间距": 不再把 EXTRA_SPACING 加入阅读器菜单(见本文件 MenuAction 注释)。
  // items.push_back({MenuAction::EXTRA_SPACING, StrId::STR_EXTRA_SPACING});
  items.push_back({MenuAction::DARK, StrId::STR_DARK});
  // items.push_back({MenuAction::ORIENTATION, StrId::STR_ORIENTATION}); // [2026-10-14] 隐藏阅读器方向选项
  // [2026-11-26 用户指令] "文字设置"统一放在"退出阅读"的前一项(与 EPUB 菜单同位置):
  //   走 activateSelected 的默认分支 setResult(MenuResult{TEXT_SETTINGS, ...}) 结束菜单,
  //   面板本体由 TxtReaderActivity 拉起。
  items.push_back({MenuAction::TEXT_SETTINGS, StrId::STR_TEXT_SETTINGS});
  items.push_back({MenuAction::EXIT_READING, StrId::STR_EXIT_READING});
  return items;
}

void TxtReaderMenuActivity::onEnter() {
  Activity::onEnter();
  requestUpdate();
}

void TxtReaderMenuActivity::onExit() { Activity::onExit(); }

bool TxtReaderMenuActivity::handleHomeGesture() {
  closeCancelled();
  return true;
}

void TxtReaderMenuActivity::closeCancelled() {
  ActivityResult result;
  result.isCancelled = true;
  // 取消也回传当前各选项值(保持原设置), action = -1 表示无动作。
  result.data = MenuResult{-1, pendingOrientation, selectedAutoTurnOption, selectedLineSpacing};
  setResult(std::move(result));
  finish();
}

const char* TxtReaderMenuActivity::getItemValue(MenuAction action) const {
  switch (action) {
    case MenuAction::AUTO_PAGE_TURN: {
      // 自动翻页右侧值: 0=关(OFF); 其余为 "N秒"(N=秒数)。
      if (selectedAutoTurnOption == 0) {
        return I18N.get(StrId::STR_STATE_OFF);
      }
      autoTurnValueText_ =
          std::to_string(selectedAutoTurnOption) + std::string(I18N.get(StrId::STR_AUTO_TURN_UNIT));
      return autoTurnValueText_.c_str();
    }
    // [2026-10-29] 隐藏"额外段落间距": EXTRA_SPACING 已从菜单移除, 不再回传其右侧值。
    // case MenuAction::EXTRA_SPACING:
    //   return I18N.get(spacingLabels[selectedLineSpacing]);
    case MenuAction::ORIENTATION: {
      // [2026-09-29] pendingOrientation 是实际枚举值, 先找其在 orientationValues 中的索引再取标签。
      int selIdx = 0;
      for (size_t i = 0; i < orientationValues.size(); ++i) {
        if (orientationValues[i] == pendingOrientation) { selIdx = static_cast<int>(i); break; }
      }
      return I18N.get(orientationLabels[selIdx]);
    }
    case MenuAction::DARK:
      return selectedDarkMode ? I18N.get(StrId::STR_STATE_ON) : I18N.get(StrId::STR_STATE_OFF);
    case MenuAction::SHAKE_PAGE_TURN:
      return SETTINGS.shakePageTurn ? I18N.get(StrId::STR_STATE_ON) : I18N.get(StrId::STR_STATE_OFF);
    default:
      return "";
  }
}

void TxtReaderMenuActivity::loop() {
  // 页码跳转弹窗优先级最高：激活时完全模态，菜单列表不可操作。
  if (pageJumpPopup.isActive()) {
    pageJumpPopup.handleInput(mappedInput, [this] { requestUpdate(); });
    // [修复] 若本次输入关闭了弹窗(确认/取消), 关闭它的 Confirm/Back 键通常仍按住或刚释放;
    //   若直接回到菜单, 下一帧 wasReleased(Confirm) 会被菜单误读为"再次激活当前项" → 弹窗重复弹出。
    //   标记 popupClosing 复用下方守卫吞掉该按键的释放, 直到松开再恢复菜单交互(与 optionPopup 同机制)。
    if (!pageJumpPopup.isActive()) {
      popupClosing = true;
    }
    return;
  }

  if (optionPopup.handleInput(mappedInput, [this] { requestUpdate(); })) {
    // 弹窗在按键按下时触发; 若这次输入关掉了弹窗, 随后的释放不能漏给菜单自身的 Back/Confirm。
    popupClosing = !optionPopup.isActive();
    return;
  }
  if (popupClosing) {
    if (mappedInput.isPressed(MappedInputManager::Button::Back) ||
        mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
      return;  // 关闭弹窗的按键仍按住
    }
    popupClosing = false;
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      return;  // 吞掉关闭弹窗的那一下释放
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    closeCancelled();
    return;
  }

  // 【作用】激活选中项: 自动翻页/行距/方向 开 popup 选值(不结束菜单),
  //   GO_TO 弹 PageJumpPopup 输入页码(完成后再回传 PageResult), 其余直接回传 MenuResult。
  auto activateSelected = [this] {
    const auto selectedAction = menuItems[selectedIndex].action;
    if (selectedAction == MenuAction::AUTO_PAGE_TURN) {
      // 自动翻页改为数字输入弹框(截图同款: 0-9 + OK + 4 行提示 + 范围 2-60)。
      //   zeroAsOff=true: 空串或 "0" 提交 0(关), 其余 clamp 到 [2,60](>60 钳上限, 1 钳 2)。
      pageJumpPopup.show(StrId::STR_AUTO_PAGE_TURN_SECONDS, 2, 60, static_cast<int>(selectedAutoTurnOption),
                         [this](int seconds) {
                           selectedAutoTurnOption = static_cast<uint8_t>(seconds);
                           requestUpdate();
                         },
                         [this]() { requestUpdate(); }, true);
      requestUpdate();
      return;
    }
    if (selectedAction == MenuAction::SHAKE_PAGE_TURN) {
      // 晃动翻页: 确认键切换 开/关(选中即翻转, 不结束菜单), 并立即持久化到 NVS。
      SETTINGS.shakePageTurn = SETTINGS.shakePageTurn ? 0 : 1;
      SETTINGS.saveToFile();
      requestUpdate();
      return;
    }
    // [2026-10-29] 隐藏"额外段落间距": EXTRA_SPACING 已从菜单移除, 不再弹窗选 紧/常/宽。
    // if (selectedAction == MenuAction::EXTRA_SPACING) {
    //   optionPopup.show(StrId::STR_EXTRA_SPACING, spacingLabels.data(),
    //                    static_cast<int>(spacingLabels.size()), selectedLineSpacing, [this](int idx) {
    //                      selectedLineSpacing = idx;
    //                      requestUpdate();
    //                    });
    //   requestUpdate();
    //   return;
    // }
    if (selectedAction == MenuAction::ORIENTATION) {
      // [2026-09-29] pendingOrientation 存实际枚举值, 先换算成列表索引做高亮。
      int selIdx = 0;
      for (size_t i = 0; i < orientationValues.size(); ++i) {
        if (orientationValues[i] == pendingOrientation) { selIdx = static_cast<int>(i); break; }
      }
      optionPopup.show(StrId::STR_ORIENTATION, orientationLabels.data(),
                       static_cast<int>(orientationLabels.size()), selIdx, [this](int idx) {
                         pendingOrientation = orientationValues[idx];
                         requestUpdate();
                       });
      requestUpdate();
      return;
    }
    if (selectedAction == MenuAction::GO_TO) {
      // 作用: PageJumpPopup::show —— 弹出数字输入页码框。
      //   完成回调用 PageResult{page} 结束本菜单；取消回调仅关闭弹框、留在菜单。
      pageJumpPopup.show(StrId::STR_GO_TO_PAGE, 1, totalPages, currentPage,
                         [this](int page) {
                           setResult(PageResult{static_cast<uint32_t>(page)});  // page 已是 1-based 显示页
                           finish();
                         },
                         [this]() { requestUpdate(); });
      requestUpdate();
      return;
    }
    // 其它项(书签/重建索引/深色/退出阅读)结束菜单并回传(action, 当前各选项值)。
    setResult(MenuResult{static_cast<int>(selectedAction), pendingOrientation, selectedAutoTurnOption,
                         selectedLineSpacing});
    finish();
  };

  const auto metrics = UITheme::getInstance().getMetrics();
  const Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const MenuGeometry geo = computeMenuGeometry(renderer, metrics, screen);
  // 触摸命中与自绘严格对齐: 步距=geo.rowPitch(行高+10), 起点=geo.menuTop, 单行命中高=行高(10px 间隙不可点)。
  // [2026-10-30] 行距 +10 后不能再用 Activity::handleListTouch —— 它固定按主题行高换算
  //   (MappedInputManager::listItemFromPoint 用 getListRowStep), 会与加大后的绘制步距错位;
  //   改用 MappedInputManager::rowTouch 直传本菜单步距(同 RecentBooksPickerActivity 自绘行高范式),
  //   Down=按住移动高亮(Consumed) / Tap=抬起激活(Activated), 语义与 handleListTouch 完全一致。
  int touchRow = selectedIndex;
  const auto touchHit =
      mappedInput.rowTouch(touchRow, geo.menuTop, geo.rowPitch, static_cast<int>(menuItems.size()), 0, INT32_MAX,
                           metrics.listRowHeight + kMenuItemRowHeightBoost);
  if (touchHit == MappedInputManager::RowTouch::Down) {
    // 作用: 按住落在某行 → 高亮移到该行但不激活(对应原 handleListTouch 的 Consumed 分支)。
    if (selectedIndex != touchRow) {
      selectedIndex = touchRow;
      requestUpdate();
    }
    return;
  }
  if (touchHit == MappedInputManager::RowTouch::Tap) {
    // 作用: 抬起落在某行 → 高亮定位到该行并激活(对应原 handleListTouch 的 Activated 分支)。
    selectedIndex = touchRow;
    activateSelected();
    return;
  }

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    selectedIndex = ButtonNavigator::nextIndex(selectedIndex, static_cast<int>(menuItems.size()));
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    selectedIndex = ButtonNavigator::previousIndex(selectedIndex, static_cast<int>(menuItems.size()));
    requestUpdate();
    return;
  }

  buttonNavigator.onNext([this] {
    selectedIndex = ButtonNavigator::nextIndex(selectedIndex, static_cast<int>(menuItems.size()));
    requestUpdate();
  });
  buttonNavigator.onPrevious([this] {
    selectedIndex = ButtonNavigator::previousIndex(selectedIndex, static_cast<int>(menuItems.size()));
    requestUpdate();
  });

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateSelected();
    return;
  }
}

// [2026-09-19 修复 popup 白底] 菜单底层绘制体: 标题 + 三列统计 + 分隔线 + 列表 + 按键提示,
//   不含 displayBuffer(由调用方在叠加弹框后统一推屏)。范式同 SettingsActivity::paintUnderlyingContent()。
void TxtReaderMenuActivity::paintUnderlyingContent() {
  renderer.clearScreen();

  const auto metrics = UITheme::getInstance().getMetrics();
  const Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const MenuGeometry geo = computeMenuGeometry(renderer, metrics, screen);

  // 标题: 书名左对齐、字号放大、顶部留白。
  const int maxTitleW = screen.width - 2 * metrics.contentSidePadding;
  const std::string truncatedTitle = renderer.truncatedText(geo.titleFont, title.c_str(), maxTitleW);
  renderer.drawText(geo.titleFont, screen.x + metrics.contentSidePadding, geo.titleY, truncatedTitle.c_str(), true,
                    EpdFontFamily::BOLD);

  // 三列统计: 标签在上、数值在下, 每列居中对齐(与参考截图一致)。
  const std::string label0 = tr(STR_READING_TIME);
  const std::string label1 = tr(STR_WHOLE_BOOK);
  const std::string label2 = tr(STR_PAGE_NUMBER);
  const std::string value0 = formatDuration(readingSeconds);
  const std::string value1 = std::to_string(bookProgressPercent) + "%";
  // currentPage 已是 1-indexed 显示页, 此处【不再 +1】。
  // [2026-10-30] 估算态在总页数后追加 "+"(同状态栏), 表示"至少、仍随阅读上探"(用户需求)。
  const std::string value2 = std::to_string(currentPage) + "/" + std::to_string(totalPages) + (pageCountEstimated_ ? "+" : "");
  drawThreeColumnLabelsAndValues(renderer, geo.statsLabelY, geo.statsValueY, geo.statFont, label0, label1, label2,
                                 value0, value1, value2);

  // 统计区与菜单区之间的分隔线。
  renderer.drawLine(screen.x + metrics.contentSidePadding, geo.separatorY,
                   screen.x + screen.width - metrics.contentSidePadding, geo.separatorY, true);

  // 八项菜单列表: 自绘圆角黑底反白选中项(参考截图样式)。
  drawMenuList(renderer, screen, metrics, geo, menuItems, selectedIndex,
               [this](MenuAction action) { return getItemValue(action); });

  // [2026-10-27 用户需求] 底部注脚: 仅当索引尚未建完(页码带 ~ 估算态)时, 在菜单底部、物理按键提示条上方
  //   留 verticalSpacing 间距显示"~ 含义"说明(中英双语经 i18n, 设备按当前语言显示)。
  //   作用: tr(STR_ESTIMATED_TOTAL_NOTE) —— 取"~ 表示图书索引未建完、总页数预估"多语言串;
  //         renderer.truncatedText —— 窄屏(X3)横向溢出时裁剪加省略号, 防止越界。
  //   布局: Y = 屏高 - 按键提示带高 - 间距 - 字高(紧贴提示带上方); X = 安全区左 + contentSidePadding(留左侧边距)。
  if (pageCountEstimated_) {
    const int pageHeight = renderer.getScreenHeight();
    const int footnoteFont = UI_12_FONT_ID;
    const int footnoteLineH = renderer.getLineHeight(footnoteFont);
    const int footnoteY = pageHeight - metrics.buttonHintsHeight - metrics.verticalSpacing - footnoteLineH;
    const int footnoteMaxW = screen.width - 2 * metrics.contentSidePadding;
    const std::string footnoteText =
        renderer.truncatedText(footnoteFont, tr(STR_ESTIMATED_TOTAL_NOTE), footnoteMaxW);
    renderer.drawText(footnoteFont, screen.x + metrics.contentSidePadding, footnoteY, footnoteText.c_str());
  }

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void TxtReaderMenuActivity::render(RenderLock&&) {
  // [2026-09-19 修复 popup 白底] 弹框激活时: 先把菜单底层画回 framebuffer(防 framebuffer 被写成白色),
  //   再叠加弹框并推屏。弹框矩形之外仍是菜单内容, 视觉上"保留原画面"。
  // OptionPopup: processRender 内部含 displayBuffer, 故此处不重复推屏。
  if (optionPopup.isActive()) {
    paintUnderlyingContent();
    optionPopup.processRender(renderer, mappedInput);
    return;
  }

  // 页码跳转弹窗激活时: 直接整屏重绘菜单+弹框并全刷。
  // [2026-10-14 回退 2026-10-12 窗口化刷新回归] 原"选中移动只窗口化局部刷新"分支跳过了
  //   paintUnderlyingContent()、只覆盖重绘弹框, 而 PageJumpPopup::render() 取消选中键不清空黑底,
  //   导致旧选中键黑块残留并被 DU 窗口反复重驱成半屏鬼影/噪点。e39p1 全刷走 LUT_SOFT 本就不闪
  //   (见 GfxRenderer.cpp:1635), 故回退为每帧整屏全刷——与"首次弹出"同一条已知无噪点路径。
  if (pageJumpPopup.isActive()) {
    paintUnderlyingContent();
    pageJumpPopup.render(renderer);
    renderer.displayBuffer();
    return;
  }

  paintUnderlyingContent();
  renderer.displayBuffer();
}
