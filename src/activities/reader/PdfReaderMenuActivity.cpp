// PdfReaderMenuActivity.cpp —— PDF 阅读器菜单(截图同款: 三列统计 + 七项列表)
//
// 本文件引入的头文件及其提供的【宏 / 类型 / 函数】:
//   "PdfReaderMenuActivity.h" —— 本 Activity 声明(MenuAction / MenuItem / buildMenuItems) / PageJumpPopup 成员
//   <GfxRenderer.h>          —— GfxRenderer(drawText/drawLine/fillRoundedRect/truncatedText/
//                           getTextWidth/getScreenWidth/getLineHeight); Color::Black/White
//   <I18n.h>                —— I18N / tr() / StrId
//   <EpdFontFamily.h>       —— EpdFontFamily::REGULAR/BOLD(getTextWidth/drawText 的字形风格参数)
//   "MappedInputManager.h"   —— MappedInputManager(Button / wasReleased / wasSwipe)
//   "activities/ActivityResult.h" —— MenuResult / PageResult(回传菜单选择或跳转页码)
//   "components/UITheme.h"   —— GUI(drawButtonHints)、UITheme::getInstance().getMetrics()/getScreenSafeArea()
//   "fontIds.h"              —— NOTOSANS_14/16_FONT_ID、UI_12_FONT_ID

#include "PdfReaderMenuActivity.h"

#include <CrossPointSettings.h>
#include <GfxRenderer.h>
#include <HalShakeSensor.h>
#include <I18n.h>

#include "MappedInputManager.h"
#include "activities/ActivityResult.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "uiTypography.h"  // [2026-11-26] kUiTitleFontId: 界面标题统一槽(唯一字号档)

namespace {

// 【作用】把累计秒数格式化成 "XhMMm"(如 61s → "0h01m", 3661s → "1h01m")。
//   【为什么总是两位分钟 + 带小时位】与截图 "0h01m" 完全一致; 单一位分钟(如 "1m")反而与截图不符。
// 【入参】seconds —— 累计阅读秒数(本书累计 + 本次会话)。
// 【返回值】std::string —— 形如 "0h01m" 的时长串。
std::string formatDuration(uint32_t seconds) {
  const uint32_t h = seconds / 3600;
  const uint32_t m = (seconds % 3600) / 60;
  char buf[16];
  snprintf(buf, sizeof(buf), "%uh%02um", h, m);
  return std::string(buf);
}

// 【作用】把三列统计文字按"标签在上、数值在下"的方式居中到屏幕的三个等分区域。
//   参考截图明确把"时长/全本/章节"与对应值分作两行, 避免标签+值挤在同一行显得拥挤。
// 【入参】r         —— 绘制目标;
//       labelY    —— 三栏标签行的顶边;
//       valueY    —— 三栏数值行的顶边;
//       fontId    —— 字号(标签/值同字号, 与截图一致);
//       l0/l1/l2  —— 三栏标签文案;
//       v0/v1/v2  —— 三栏数值文案。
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

// 菜单自绘布局参数: 标题/统计/分隔线/菜单区的顶边与字号统一从这里算出,
// render() 与 loop() 共用, 保证绘制与触摸命中完全一致。
struct MenuGeometry {
  int titleY;       // 书名副标题顶边(标题用 drawText, y 即字框顶边)
  int statsLabelY;  // 统计标签行顶边
  int statsValueY;  // 统计数值行顶边
  int separatorY;   // 分隔线 y
  int menuTop;      // 菜单第一项顶边
  int menuHeight;   // 菜单区可用高度
  int titleFont;
  int statFont;
  int menuFont;
};

MenuGeometry computeMenuGeometry(GfxRenderer& renderer, const ThemeMetrics& metrics, const Rect& screen) {
  MenuGeometry g;
  // 标题比 drawHeader 更大一号并左对齐, 顶部留 10px 透气。
  g.titleFont = kUiTitleFontId;  // [2026-11-26 统一标题槽] uiTypography.h kUiTitleFontId, 改一处即全局生效
  g.statFont = UI_12_FONT_ID;
  g.menuFont = NOTOSANS_14_FONT_ID;

  g.titleY = screen.y + metrics.topPadding + 10;
  // 统计标签行在标题下方, 间隔一个 verticalSpacing。
  g.statsLabelY = g.titleY + renderer.getLineHeight(g.titleFont) + metrics.verticalSpacing;
  // 数值行在标签行下方: 原间隔 4px 被反馈"标题与时间挨太近" → 加 10 变成 14px。
  // 三列(时长/全本/页码)共用这两行顶边, 故一处调整即三列同步生效。
  g.statsValueY = g.statsLabelY + renderer.getLineHeight(g.statFont) + 14;
  // 分隔线在数值行下方, 再隔一个 verticalSpacing。
  g.separatorY = g.statsValueY + renderer.getLineHeight(g.statFont) + metrics.verticalSpacing;
  // 菜单区从分隔线下方开始, 底部再留一个 verticalSpacing 给按键提示透气。
  g.menuTop = g.separatorY + 1 + metrics.verticalSpacing;
  g.menuHeight = screen.y + screen.height - g.menuTop - metrics.verticalSpacing;
  return g;
}

// 【作用】自绘 PDF 菜单列表, 选中项为圆角黑底反白(参考截图样式), 未选中为黑字白底。
//   行高固定取当前主题的 listRowHeight, 与 Activity::handleListTouch 的命中算法保持一致。
// 【入参】renderer              —— 绘制目标;
//       screen                —— 安全绘制区(已扣除 button hints);
//       metrics               —— 当前主题度量;
//       geo                   —— 由 computeMenuGeometry 算出的布局参数(取 menuTop/menuFont);
//       items                 —— 菜单项;
//       selectedIndex         —— 当前选中索引;
//       autoTurnValue         —— 自动翻页当前值的右侧显示文案(关/OFF 或 "N秒")。
// 【返回值】无(直接绘制)。
void drawMenuList(GfxRenderer& renderer, const Rect& screen, const ThemeMetrics& metrics, const MenuGeometry& geo,
                  const std::vector<PdfReaderMenuActivity::MenuItem>& items, int selectedIndex,
                  const char* autoTurnValue) {
  constexpr int kItemHPadding = 8;   // 文字相对项框的左右内边距, 与 LyraTheme 保持一致。
  constexpr int kCornerRadius = 12;  // 与工程其它圆角组件同一半径。
  const int rowH = metrics.listRowHeight;
  const int itemW = screen.width - 2 * metrics.contentSidePadding;
  const int itemX = screen.x + metrics.contentSidePadding;
  const int lineH = renderer.getLineHeight(geo.menuFont);
  const int textYOffset = (rowH - lineH) / 2;  // 文字在行内垂直居中

  for (size_t i = 0; i < items.size(); ++i) {
    const int itemY = geo.menuTop + static_cast<int>(i) * rowH;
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

    // 自动翻页项在右侧显示当前值(关/OFF 或 "N秒"), 选中态反白。
    if (items[i].action == PdfReaderMenuActivity::MenuAction::AUTO_PAGE_TURN) {
      const char* value = autoTurnValue;
      const int valueW = renderer.getTextWidth(geo.menuFont, value, EpdFontFamily::REGULAR);
      const int valueX = itemX + itemW - kItemHPadding - valueW;
      renderer.drawText(geo.menuFont, valueX, textY, value, blackInk, EpdFontFamily::REGULAR);
    } else if (items[i].action == PdfReaderMenuActivity::MenuAction::SHAKE_PAGE_TURN) {
      // 晃动翻页项在右侧显示当前开关(开/关), 选中态反白。
      const char* value =
          SETTINGS.shakePageTurn ? I18N.get(StrId::STR_STATE_ON) : I18N.get(StrId::STR_STATE_OFF);
      const int valueW = renderer.getTextWidth(geo.menuFont, value, EpdFontFamily::REGULAR);
      const int valueX = itemX + itemW - kItemHPadding - valueW;
      renderer.drawText(geo.menuFont, valueX, textY, value, blackInk, EpdFontFamily::REGULAR);
    }
  }
}

}  // namespace

PdfReaderMenuActivity::PdfReaderMenuActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                             const std::string& title, const uint32_t readingSeconds,
                                             const int bookProgressPercent, const int currentPage, const int totalPages,
                                             const uint8_t currentAutoTurnOption)
    : Activity("PdfReaderMenu", renderer, mappedInput),
      menuItems(buildMenuItems()),
      title(title),
      readingSeconds(readingSeconds),
      bookProgressPercent(bookProgressPercent),
      currentPage(currentPage),
      totalPages(totalPages),
      selectedAutoTurnOption(currentAutoTurnOption) {}

std::vector<PdfReaderMenuActivity::MenuItem> PdfReaderMenuActivity::buildMenuItems() {
  std::vector<MenuItem> items;
  items.reserve(7);
  // [2026-09-24] 蓝牙功能暂时隐藏: 不再把 MenuAction::BLUETOOTH 加入菜单(用户要求先隐藏 PDF 阅读器菜单的蓝牙项)。
  //   菜单项顺序: 自动翻页 / [晃动翻页(仅 e39p1)] / 章节 / 跳转 / 设为壁纸 / 设为封面 / 退出阅读。
  items.push_back({MenuAction::AUTO_PAGE_TURN, StrId::STR_AUTO_PAGE_TURN});
  // 晃动翻页: 仅 e39p1(板载 MXC6655XA)显示; 默认开, 在阅读菜单内确认键切换。
  if (halShakeSensor.isSupported()) {
    items.push_back({MenuAction::SHAKE_PAGE_TURN, StrId::STR_SHAKE_PAGE_TURN});
  }
  items.push_back({MenuAction::CHAPTER, StrId::STR_CHAPTER});
  items.push_back({MenuAction::GO_TO, StrId::STR_GO_TO});
  items.push_back({MenuAction::SET_AS_WALLPAPER, StrId::STR_SET_AS_WALLPAPER});
  items.push_back({MenuAction::SET_AS_COVER, StrId::STR_SET_AS_COVER});
  items.push_back({MenuAction::EXIT_READING, StrId::STR_EXIT_READING});
  return items;
}

void PdfReaderMenuActivity::onEnter() {
  Activity::onEnter();
  requestUpdate();
}

void PdfReaderMenuActivity::onExit() { Activity::onExit(); }

bool PdfReaderMenuActivity::handleHomeGesture() {
  closeCancelled();
  return true;
}

void PdfReaderMenuActivity::closeCancelled() {
  ActivityResult result;
  result.isCancelled = true;
  // 取消也回传当前自动翻页选项(保持原设置), action = -1 表示无动作
  result.data = MenuResult{-1, 0, selectedAutoTurnOption};
  setResult(std::move(result));
  finish();
}

void PdfReaderMenuActivity::loop() {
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

  // 【作用】激活选中项: 自动翻页开 popup 选间隔(不结束菜单),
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
    if (selectedAction == MenuAction::GO_TO) {
      // 作用: PageJumpPopup::show —— 弹出数字输入页码框。
      //   完成回调用 PageResult{page} 结束本菜单；取消回调仅关闭弹框、留在菜单。
      pageJumpPopup.show(StrId::STR_GO_TO_PAGE, 1, totalPages, currentPage,
                         [this](int page) {
                           // 提交：回传 PageResult 给 PdfReaderActivity
                           setResult(PageResult{static_cast<uint32_t>(page)});
                           finish();
                         },
                         [this]() {
                           // 取消：关闭弹框，留在菜单
                           requestUpdate();
                         });
      requestUpdate();
      return;
    }
    // 其它项结束菜单并回传(action, 0, 当前自动翻页选项)。自动翻页的值由 openReaderMenu 的回传统一应用。
    setResult(MenuResult{static_cast<int>(selectedAction), 0, selectedAutoTurnOption});
    finish();
  };

  const auto metrics = UITheme::getInstance().getMetrics();
  const Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const MenuGeometry geo = computeMenuGeometry(renderer, metrics, screen);
  // 触摸命中区域与自绘菜单区严格对齐: 行高=listRowHeight, 起点=geo.menuTop, 高度=geo.menuHeight。
  switch (handleListTouch(selectedIndex, static_cast<int>(menuItems.size()), geo.menuTop, geo.menuHeight, false)) {
    case ListTouchResult::Activated:
      activateSelected();
      return;
    case ListTouchResult::Consumed:
      return;
    case ListTouchResult::None:
      break;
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
//   不含 displayBuffer(由调用方在叠加弹框后统一推屏)。范式同 SettingsActivity / TxtReaderMenuActivity。
void PdfReaderMenuActivity::paintUnderlyingContent() {
  renderer.clearScreen();

  const auto metrics = UITheme::getInstance().getMetrics();
  const Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const MenuGeometry geo = computeMenuGeometry(renderer, metrics, screen);

  // 标题: 书名左对齐、字号放大、顶部留白, 避免像旧版那样贴紧状态栏。
  //   超长书名用 truncatedText 截断并加省略号, 不会超出屏幕。
  const int maxTitleW = screen.width - 2 * metrics.contentSidePadding;
  const std::string truncatedTitle = renderer.truncatedText(geo.titleFont, title.c_str(), maxTitleW);
  renderer.drawText(geo.titleFont, screen.x + metrics.contentSidePadding, geo.titleY, truncatedTitle.c_str(), true,
                    EpdFontFamily::BOLD);

  // 三列统计: 标签在上、数值在下, 每列居中对齐(与参考截图一致)。
  const std::string label0 = tr(STR_READING_TIME);
  const std::string label1 = tr(STR_WHOLE_BOOK);
  const std::string label2 = tr(STR_CHAPTER);
  const std::string value0 = formatDuration(readingSeconds);
  const std::string value1 = std::to_string(bookProgressPercent) + "%";
  // 注意: currentPage 已是 1-indexed 显示页(由 openReaderMenu 传入 displayPage = currentPage+1),
  //   与 EPUB 菜单一致, 此处【不再 +1】。
  const std::string value2 = std::to_string(currentPage) + "/" + std::to_string(totalPages);
  drawThreeColumnLabelsAndValues(renderer, geo.statsLabelY, geo.statsValueY, geo.statFont, label0, label1, label2,
                               value0, value1, value2);

  // 统计区与菜单区之间的分隔线, 视觉上把"信息"和"操作"分开, 解决旧版拥挤感。
  renderer.drawLine(screen.x + metrics.contentSidePadding, geo.separatorY,
                    screen.x + screen.width - metrics.contentSidePadding, geo.separatorY, true);

  // 七项菜单列表: 自绘圆角黑底反白选中项(参考截图样式)。
  // 自动翻页右侧值: 0=关(OFF); 否则 "N秒"(N=秒数)。
  std::string autoTurnValue = (selectedAutoTurnOption == 0)
                                  ? std::string(I18N.get(StrId::STR_STATE_OFF))
                                  : std::to_string(selectedAutoTurnOption) +
                                        std::string(I18N.get(StrId::STR_AUTO_TURN_UNIT));
  drawMenuList(renderer, screen, metrics, geo, menuItems, selectedIndex, autoTurnValue.c_str());

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void PdfReaderMenuActivity::render(RenderLock&&) {
  // [2026-09-19 修复 popup 白底] 弹框激活时: 先把菜单底层画回 framebuffer(防 framebuffer 被写成白色),
  //   再叠加弹框并推屏。弹框矩形之外仍是菜单内容, 视觉上"保留原画面"。
  // OptionPopup: processRender 内部含 displayBuffer, 故此处不重复推屏。
  if (optionPopup.isActive()) {
    paintUnderlyingContent();
    optionPopup.processRender(renderer, mappedInput);
    return;
  }

  // 页码跳转弹窗激活时: 直接整屏重绘菜单+弹框并全刷。
  // [2026-10-14 回退 2026-10-12 窗口化刷新回归] 同 TxtReaderMenuActivity: 原窗口化分支跳过
  //   paintUnderlyingContent 只覆盖重绘弹框, 配合 render() 取消选中不清黑底, 导致半屏鬼影/噪点。
  //   e39p1 全刷走 LUT_SOFT 不闪(见 GfxRenderer.cpp:1635), 故回退为每帧整屏全刷。
  if (pageJumpPopup.isActive()) {
    paintUnderlyingContent();
    pageJumpPopup.render(renderer);
    renderer.displayBuffer();
    return;
  }

  paintUnderlyingContent();
  renderer.displayBuffer();
}
