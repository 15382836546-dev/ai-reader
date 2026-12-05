#include "EpubReaderMenuActivity.h"

#include <CrossPointSettings.h>
#include <EpdFontFamily.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>  // 全局 display: onEnter/onExit 设置白刷周期(setWhiteFlashPeriod)
#include <HalShakeSensor.h>
#include <I18n.h>

#include <functional>

#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "uiTypography.h"  // [2026-11-26] kUiTitleFontId: 界面标题统一槽(唯一字号档)

// [2026-10-19] 菜单头部改为 TXT/PDF 菜单同款"三列统计"样式(用户要求: 与 TXT 阅读器一致)。
//   以下自绘辅助函数(formatDuration/drawThreeColumnLabelsAndValues/MenuGeometry/
//   computeMenuGeometry/drawMenuList)逐行取自 TxtReaderMenuActivity.cpp 的同名匿名命名空间实现,
//   仅 MenuItem 类型换成本菜单的枚举 —— 三家阅读器菜单头部视觉完全统一。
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

// 菜单列表行距附加量: [2026-10-30 用户需求] 与 TXT 菜单同款 —— 每行步距在主题行高基础上 +10px。
//   绘制(drawMenuList)与触摸命中(loop 的 rowTouch)必须共用同一 pitch; 不能走 Activity::handleListTouch
//   (它固定按主题行高换算, 见 MappedInputManager.cpp:171), 改用 rowTouch 直传步距。
constexpr int kMenuItemRowGap = 10;

// 菜单选中框高度加高量: [2026-10-30 用户需求] "选中框高度调高一点" —— 高亮圆角黑框在主题行高
//   (LyraMetrics::listRowHeight)基础上额外 +8px。行步距(rowPitch)随行框同步 +8, 保持框间 10px 空隙不变;
//   绘制(drawMenuList)与触摸命中(loop 的 rowTouch 单行命中高)共用同一值。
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
  // 统计"标签行↔数值行"的间距: 与 TXT 菜单同款 14(原 4, 用户反馈"标题与时间挨太近" +10)。
  g.statsValueY = g.statsLabelY + renderer.getLineHeight(g.statFont) + 14;
  g.separatorY = g.statsValueY + renderer.getLineHeight(g.statFont) + metrics.verticalSpacing;
  g.menuTop = g.separatorY + 1 + metrics.verticalSpacing;
  g.menuHeight = screen.y + screen.height - g.menuTop - metrics.verticalSpacing;
  // 行步距 = 加高后的行框(主题行高+8) + 额外向下间距(+10); 绘制与触摸命中共用。
  g.rowPitch = metrics.listRowHeight + kMenuItemRowHeightBoost + kMenuItemRowGap;
  return g;
}

// 【作用】自绘菜单列表, 选中项为圆角黑底反白, 未选中为黑字白底;
//   有右侧值时(自动翻页/晃动翻页)在右端绘制当前值。
// 【入参】renderer/screen/metrics/geo/items/selectedIndex/getValue —— 绘制目标、安全区、主题度量、
//        布局参数、菜单项、选中索引、以及"按动作取右侧值文案"的回调。
// 【返回值】无(直接绘制)。
void drawMenuList(GfxRenderer& renderer, const Rect& screen, const ThemeMetrics& metrics, const MenuGeometry& geo,
                  const std::vector<EpubReaderMenuActivity::MenuItem>& items, int selectedIndex,
                  const std::function<const char*(EpubReaderMenuActivity::MenuAction)>& getValue) {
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
      // 作用: fillRoundedRect(x,y,w,h,radius,color) —— 用指定颜色填充圆角矩形(Black=黑底反白)。
      renderer.fillRoundedRect(itemX, itemY, itemW, rowH, kCornerRadius, Color::Black);
    }

    const bool blackInk = !selected;
    const char* label = I18N.get(items[i].labelId);
    const int textY = itemY + textYOffset;
    renderer.drawText(geo.menuFont, itemX + kItemHPadding, textY, label, blackInk, EpdFontFamily::REGULAR);

    // 右侧值: 自动翻页/晃动翻页 显示当前选择(选中态反白)。
    const char* value = getValue(items[i].action);
    if (value && value[0] != '\0') {
      const int valueW = renderer.getTextWidth(geo.menuFont, value, EpdFontFamily::REGULAR);
      const int valueX = itemX + itemW - kItemHPadding - valueW;
      renderer.drawText(geo.menuFont, valueX, textY, value, blackInk, EpdFontFamily::REGULAR);
    }
  }
}

}  // namespace

EpubReaderMenuActivity::EpubReaderMenuActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                               const std::string& title, const uint32_t readingSeconds,
                                               const int currentPage, const int totalPages,
                                               const int bookProgressPercent, const uint8_t currentOrientation,
                                               const uint8_t currentAutoTurnOption, const bool hasFootnotes,
                                               const bool pageCountEstimated)
    : Activity("EpubReaderMenu", renderer, mappedInput),
      menuItems(buildMenuItems(hasFootnotes)),
      title(title),
      pendingOrientation(currentOrientation),
      selectedPageTurnOption(currentAutoTurnOption),
      currentPage(currentPage),
      totalPages(totalPages),
      pageCountEstimated_(pageCountEstimated),
      bookProgressPercent(bookProgressPercent),
      readingSeconds(readingSeconds) {}

std::vector<EpubReaderMenuActivity::MenuItem> EpubReaderMenuActivity::buildMenuItems(bool hasFootnotes) {
  std::vector<MenuItem> items;
  // [2026-09-08] 移除 DISPLAY_QR / SYNC 两个菜单项(用户要求); KOReader 同步仍可经
  //   长按 Confirm(LP_MENU_KOSYNC 设置)触发, QR 展示功能整体下线。
  items.reserve(10);
  items.push_back({MenuAction::SELECT_CHAPTER, StrId::STR_SELECT_CHAPTER});
  // [2026-11-26 用户指令] "本书字体"菜单项已删(并入文字设置面板"字体" tab, 见面板 v8 注释)。
  // [2026-10-30 用户要求] 隐藏"脚注"菜单项: 仅摘掉菜单项, MenuAction::FOOTNOTES 与脚注功能本体保留
  //   (恢复入口删掉下方注释即可)。hasFootnotes 参数随之不再使用, 保留签名以免动头文件/构造函数。
  // if (hasFootnotes) {
  //   items.push_back({MenuAction::FOOTNOTES, StrId::STR_FOOTNOTES});
  // }
  (void)hasFootnotes;  // 标记未使用, 避免编译告警
  // [2026-10-29] 书签查看项常显(对齐 TXT 菜单 TxtReaderMenuActivity.cpp:165 无条件 push):
  //   即使本书暂无书签也允许进入查看页(看空状态); 原 if(hasBookmarks) 门控会形成死锁 ——
  //   长按加书签默认开后, 无书签时反而进不去查看页。
  items.push_back({MenuAction::BOOKMARKS, StrId::STR_BOOKMARKS});
  // [2026-10-19] 隐藏"切换书签"菜单项(用户要求); addBookmark() 及 BOOKMARKS 列表入口保留。
  // items.push_back({MenuAction::TOGGLE_BOOKMARK, StrId::STR_TOGGLE_BOOKMARK});
  // [2026-10-19] 隐藏"Look Up(查词)"菜单项(用户要求, 全部隐藏): 字典功能 2026-10-17 已在
  //   EpubReaderActivity 侧注释掉 DICTIONARY 分支, 本项点击无响应, 故一并从菜单移除死入口。
  // items.push_back({MenuAction::DICTIONARY, StrId::STR_LOOKUP});
  // items.push_back({MenuAction::ROTATE_SCREEN, StrId::STR_ORIENTATION}); // [2026-10-14] 隐藏阅读器方向选项
  items.push_back({MenuAction::AUTO_PAGE_TURN, StrId::STR_AUTO_PAGE_TURN});
  // 晃动翻页: 仅 e39p1(板载 MXC6655XA)显示; 默认开, 在阅读菜单内确认键切换。
  if (halShakeSensor.isSupported()) {
    items.push_back({MenuAction::SHAKE_PAGE_TURN, StrId::STR_SHAKE_PAGE_TURN});
  }
  // [2026-11-23 用户指令"深色做成记忆开关"] 深色(阅读反色)开关: 与 TXT 菜单同款(STR_DARK),
  //   确认键翻转 SETTINGS.readerDarkMode 并落盘, 立即应用/恢复 facade 反色(见 activateSelected
  //   的 DARK 分支)。右侧值显示当前 开/关。
  items.push_back({MenuAction::DARK, StrId::STR_DARK});
#ifndef E39P1_JLX
  // [E39P1_JLX] env:e39p1_jlx(-DE39P1_JLX=1)隐藏"跳转"入口(用户要求); 其它 env 不变。
  //   [2026-11-11 用户指令] 原 GO_TO_PERCENT("跳到 %", 整书百分比滑条)改为 GO_TO_PAGE("跳转"):
  //   与 TXT 阅读器 GO_TO 同款 PageJumpPopup 数字页码输入, 范围仅当前章节(见 MenuAction 注释)。
  //   仅摘掉菜单项时, MenuAction::GO_TO_PAGE 枚举与整书滑条 EpubReaderPercentSelectionActivity 保留
  //   —— 恢复入口删掉本守卫即可。
  items.push_back({MenuAction::GO_TO_PAGE, StrId::STR_GO_TO});
#endif
  // [2026-10-30 用户要求] 隐藏"截图"与"删除书籍缓存"菜单项: 仅摘掉菜单项, MenuAction 枚举与
  //   EpubReaderActivity 侧的 SCREENSHOT/DELETE_CACHE 处理分支保留(恢复入口删掉注释即可)。
  // items.push_back({MenuAction::SCREENSHOT, StrId::STR_SCREENSHOT_BUTTON});
  // [2026-11-26 用户指令] "文字设置"统一放在"退出阅读"的前一项(与 TXT 菜单同位置):
  //   走 activateSelected 的默认分支 setResult(MenuResult{TEXT_SETTINGS, ...}) 结束菜单,
  //   面板本体由 EpubReaderActivity 拉起。
  items.push_back({MenuAction::TEXT_SETTINGS, StrId::STR_TEXT_SETTINGS});
  items.push_back({MenuAction::GO_HOME, StrId::STR_GO_HOME_BUTTON});
  // items.push_back({MenuAction::DELETE_CACHE, StrId::STR_DELETE_CACHE});
  return items;
}

void EpubReaderMenuActivity::onEnter() {
  Activity::onEnter();
  // [2026-11-07 用户指令] EPUB 菜单页保持白刷: period=1000000(传书屏同款) = 计数永远达不到 →
  //   本页每次刷新都走 LUT_SOFT 白闪, 不出现黑刷。返回阅读器时在 onExit 恢复阅读器周期
  //   (0 = 翻页黑刷), 否则白刷周期被本页的 1000000 永久覆盖。
  // 作用: display.setWhiteFlashPeriod(1000000) —— 设置 baseless 降级分支的白刷周期。
  display.setWhiteFlashPeriod(1000000);
  // [2026-11-07 用户指令] 进入菜单的首帧由"真·黑刷(LUT_GC 全清)"改为"白刷全清(LUT_SOFT)":
  //   同样清掉进入菜单前的阅读帧残影/鬼影、建立干净基准, 仅过渡形态黑闪→白闪, 与本页后续帧
  //   (period=1000000 白刷)保持一致。首帧 render() 的 displayBuffer 消费本预约。
  // 作用: renderer.forceSoftClearNext() —— 清白基准 + 强制全清 + 预约白侧波形(UC8279 走 LUT_SOFT)。
  renderer.forceSoftClearNext();
  requestUpdate();
}

void EpubReaderMenuActivity::onExit() {
  // [2026-11-07 用户指令] 恢复阅读器的翻页黑闪周期(period=0 = 每帧 LUT_GC 黑闪), 见 onEnter 注释。
  display.setWhiteFlashPeriod(0);
  Activity::onExit();
}

void EpubReaderMenuActivity::closeCancelled() {
  ActivityResult result;
  result.isCancelled = true;
  result.data = MenuResult{-1, pendingOrientation, selectedPageTurnOption};
  setResult(std::move(result));
  finish();
}

bool EpubReaderMenuActivity::handleHomeGesture() {
  closeCancelled();
  return true;
}

void EpubReaderMenuActivity::loop() {
  // 自动翻页数字输入弹框优先级最高: 激活时完全模态, 菜单列表不可操作。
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
    // The popup acts on button press; if that input closed it, the trailing
    // release must be swallowed below (Back would close the menu, Confirm
    // would re-activate the selected item).
    popupClosing = !optionPopup.isActive();
    return;
  }
  if (popupClosing) {
    if (mappedInput.isPressed(MappedInputManager::Button::Back) ||
        mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
      return;  // closing press still held
    }
    popupClosing = false;
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      return;  // swallow the release that closed the popup
    }
  }

  // [2026-11-12 用户指令] GO_TO_PAGE 延迟结束点: OK 键(Confirm)的释放已被上方 popupClosing
  //   吞掉(按下帧提交 → popupClosing=true → 释放帧吞掉; 触摸提交则无按键事件直接到这里),
  //   此刻带结果结束菜单, 释放事件不会再落回阅读器 loop 被 wasReleased(Confirm) 误读
  //   为"再开菜单" —— 确认跳页后停在目标页。
  if (pendingJumpPage_ >= 0) {
    setResult(MenuResult{static_cast<int>(MenuAction::GO_TO_PAGE), pendingOrientation,
                         selectedPageTurnOption, /*lineSpacing=*/0, /*jumpPage=*/pendingJumpPage_});
    pendingJumpPage_ = -1;
    finish();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    closeCancelled();
    return;
  }

  auto activateSelected = [this] {
    const auto selectedAction = menuItems[selectedIndex].action;
    if (selectedAction == MenuAction::ROTATE_SCREEN) {
      // [2026-09-29] pendingOrientation 存实际枚举值, 先换算成列表索引做高亮。
      int selIdx = 0;
      for (size_t i = 0; i < orientationValues.size(); ++i) {
        if (orientationValues[i] == pendingOrientation) { selIdx = static_cast<int>(i); break; }
      }
      optionPopup.show(StrId::STR_ORIENTATION, orientationLabels.data(), static_cast<int>(orientationLabels.size()),
                       selIdx, [this](int idx) {
                         pendingOrientation = orientationValues[idx];
                         requestUpdate();
                       });
      requestUpdate();
      return;
    }

    if (selectedAction == MenuAction::AUTO_PAGE_TURN) {
      // 自动翻页改为数字输入弹框(截图同款: 0-9 + OK + 4 行提示 + 范围 2-60)。
      //   zeroAsOff=true: 空串或 "0" 提交 0(关), 其余 clamp 到 [2,60](>60 钳上限, 1 钳 2)。
      pageJumpPopup.show(StrId::STR_AUTO_PAGE_TURN_SECONDS, 2, 60, static_cast<int>(selectedPageTurnOption),
                         [this](int seconds) {
                           selectedPageTurnOption = static_cast<uint8_t>(seconds);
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

    if (selectedAction == MenuAction::DARK) {
      // [2026-11-23 用户指令"深色做成记忆开关"] 深色(阅读反色): 确认键切换 开/关(不结束菜单),
      //   持久化 SETTINGS.readerDarkMode 到 NVS(下次打开图书按开关状态进入深色; 恢复出厂回关),
      //   同时立即应用/恢复 facade 层反色 —— 本会话内所有阅读界面跟随, 退出阅读自动恢复白底
      //   (EpubReaderActivity onExit 兜底复位)。
      SETTINGS.readerDarkMode = SETTINGS.readerDarkMode ? 0 : 1;
      display.setInverted(SETTINGS.readerDarkMode != 0);
      SETTINGS.saveToFile();
      requestUpdate();
      return;
    }

    if (selectedAction == MenuAction::GO_TO_PAGE) {
      // [2026-11-11 用户指令] "跳转"改为与 TXT 阅读器 GO_TO 同款操作(TxtReaderMenuActivity.cpp:333
      //   逐字同构): PageJumpPopup 数字页码输入弹框(0-9 + OK + 长按返回取消)。
      //   【范围仅当前章节】min=1, max=totalPages(构造时由 openReaderMenu 传入的
      //   section->estimatedTotalPages(), 即章内总页数), 默认值=当前章内页 —— 不做整书百分比。
      //   完成回传 MenuResult{GO_TO_PAGE, ..., jumpPage=1-based 章内页} 结束菜单;
      //   取消回调仅关闭弹框、留在菜单(与 TXT 完全一致)。
      if (totalPages < 1) {
        // 章内总页数未知(极端: section 尚未建出任何页) → 不弹窗, 直接结束菜单无动作。
        setResult(MenuResult{static_cast<int>(MenuAction::GO_TO_PAGE), pendingOrientation, selectedPageTurnOption});
        finish();
        return;
      }
      pageJumpPopup.show(StrId::STR_GO_TO_PAGE, 1, totalPages, currentPage,
                         [this](int page) {
                           // [2026-11-12 用户指令"Go To 确认后停在目标页, 不再弹 menu"] 不在此
                           //   setResult+finish(原实现在弹窗 onComplete 即 Confirm【按下】帧直接
                           //   结束菜单, OK 键的【释放】事件落回阅读器 loop, 被 :828 wasReleased(
                           //   Confirm) 误读为"再开菜单")。改为只记 pendingJumpPage_, 由 loop()
                           //   的 popupClosing 机制吞掉释放后再结束 —— 释放已在菜单内消费。
                           pendingJumpPage_ = page;
                           requestUpdate();
                         },
                         [this]() { requestUpdate(); });
      requestUpdate();
      return;
    }

    setResult(MenuResult{static_cast<int>(selectedAction), pendingOrientation, selectedPageTurnOption});
    finish();
  };

  auto metrics = UITheme::getInstance().getMetrics();
  Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  // [2026-10-19] 触摸命中区改用与绘制同一份 computeMenuGeometry(三列统计样式后菜单区顶边变了,
  //   不再是旧 header/tabBar 布局), 保证"画在哪、摸哪命中"完全一致(与 TXT 菜单同范式)。
  // [2026-10-30] 行距 +10 后不能再用 Activity::handleListTouch(固定按主题行高换算, 会与绘制步距
  //   错位); 改用 MappedInputManager::rowTouch 直传 geo.rowPitch, Down/Tap 语义与原实现一致。
  const MenuGeometry geo = computeMenuGeometry(renderer, metrics, screen);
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

  // Handle navigation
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

void EpubReaderMenuActivity::paintUnderlyingContent() {
  renderer.clearScreen();

  const auto metrics = UITheme::getInstance().getMetrics();
  const Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const MenuGeometry geo = computeMenuGeometry(renderer, metrics, screen);

  // [2026-10-19] 头部改为 TXT/PDF 菜单同款三列统计(用户要求: 与 TXT 阅读器一致)。
  // 标题: 书名左对齐、字号放大、顶部留白; 超长书名截断加省略号。
  const int maxTitleW = screen.width - 2 * metrics.contentSidePadding;
  const std::string truncatedTitle = renderer.truncatedText(geo.titleFont, title.c_str(), maxTitleW);
  renderer.drawText(geo.titleFont, screen.x + metrics.contentSidePadding, geo.titleY, truncatedTitle.c_str(), true,
                    EpdFontFamily::BOLD);

  // 三列统计: 标签在上、数值在下, 每列居中对齐 —— Time / Whole Book / Chapter。
  //   第三列用 STR_CHAPTER(章节)而非 STR_PAGE_NUMBER: EPUB 没有全书总页数(进度按字节比例),
  //   currentPage/totalPages 是"当前章节内页码 9/19", 与 PDF 菜单同款标签, 避免语义错标成全书页。
  const std::string label0 = tr(STR_READING_TIME);
  const std::string label1 = tr(STR_WHOLE_BOOK);
  const std::string label2 = tr(STR_CHAPTER);
  const std::string value0 = formatDuration(readingSeconds);
  const std::string value1 = std::to_string(bookProgressPercent) + "%";
  // currentPage 由 openReaderMenu 传入时已 +1(1-indexed 显示页), 此处【不再 +1】。
  const std::string value2 = std::to_string(currentPage) + "/" + std::to_string(totalPages);
  drawThreeColumnLabelsAndValues(renderer, geo.statsLabelY, geo.statsValueY, geo.statFont, label0, label1, label2,
                                 value0, value1, value2);

  // 统计区与菜单区之间的分隔线。
  renderer.drawLine(screen.x + metrics.contentSidePadding, geo.separatorY,
                    screen.x + screen.width - metrics.contentSidePadding, geo.separatorY, true);

  // 菜单列表: 自绘圆角黑底反白选中项(与 TXT/PDF 菜单同款)。
  drawMenuList(renderer, screen, metrics, geo, menuItems, selectedIndex,
               [this](MenuAction action) {
                 if (action == MenuAction::AUTO_PAGE_TURN) {
                   // 自动翻页右侧值: 0=关(OFF); 否则 "N秒"(N=秒数)。
                   if (selectedPageTurnOption == 0) {
                     return I18N.get(StrId::STR_STATE_OFF);
                   }
                   autoTurnValueText_ =
                       std::to_string(selectedPageTurnOption) + std::string(I18N.get(StrId::STR_AUTO_TURN_UNIT));
                   return autoTurnValueText_.c_str();
                 }
                 if (action == MenuAction::SHAKE_PAGE_TURN) {
                   // 晃动翻页右侧值: 当前开/关状态。
                   return SETTINGS.shakePageTurn ? I18N.get(StrId::STR_STATE_ON) : I18N.get(StrId::STR_STATE_OFF);
                 }
                 if (action == MenuAction::DARK) {
                   // [2026-11-23 用户指令"深色做成记忆开关"] 深色右侧值: 当前开/关状态(持久化开关)。
                   return SETTINGS.readerDarkMode ? I18N.get(StrId::STR_STATE_ON) : I18N.get(StrId::STR_STATE_OFF);
                 }
                 return "";
               });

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

  // Footer / Hints
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void EpubReaderMenuActivity::render(RenderLock&&) {
  if (optionPopup.processRender(renderer, mappedInput)) return;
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
  // [2026-10-19] 三列统计改版后 paintUnderlyingContent 不再内置推屏(与 TXT 菜单同范式), 由此处统一推屏。
  renderer.displayBuffer();
}
