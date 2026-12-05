#pragma once
#include <Epub.h>
#include <I18n.h>
#include <CrossPointSettings.h>

#include <string>
#include <vector>

#include "activities/Activity.h"
#include "components/OptionPopup.h"
#include "components/PageJumpPopup.h"
#include "util/ButtonNavigator.h"

class EpubReaderMenuActivity final : public Activity {
 public:
  // Menu actions available from the reader menu.
  // [2026-09-08] DISPLAY_QR / SYNC removed from the menu (QR feature dropped;
  // KOReader sync still reachable via long-press Confirm when configured).
  enum class MenuAction {
    SELECT_CHAPTER,
    // [2026-11-26 用户指令] BOOK_FONT("本书字体")菜单项已删除 —— 能力整体并入文字设置面板
    //   的"字体" tab(见 TextSettingsPanelActivity v8 注释)。枚举值保留(不 reuse, 防旧调用
    //   方误配), 菜单不再 push 此项。
    BOOK_FONT,
    // [2026-11-25 用户指令] 文字设置(Kindle 式面板): 大小(当前字体支持的字号)+版式(行距/段距/对齐/
    //   页边距)。确认键结束菜单回传 MenuResult{TEXT_SETTINGS}, 由 EpubReaderActivity 拉起
    //   TextSettingsPanelActivity; 面板回传 TextSettingsResult{layoutChanged} 触发一次性重排。
    //   [2026-11-26 v8] 面板扩为四 tab: 字体/字号/布局/样式(本书字体与样式开关并入面板)。
    TEXT_SETTINGS,
    FOOTNOTES,
    // [2026-11-11 用户指令] 原 GO_TO_PERCENT(整书百分比滑条)改为 GO_TO_PAGE: 与 TXT 阅读器
    //   GO_TO 同款 PageJumpPopup 数字页码输入, 但范围仅【当前章节】(1..章内总页数) —— 不做
    //   整书跳转。弹窗在菜单内弹出(复用本 Activity 已有的 pageJumpPopup 成员), 页码经
    //   MenuResult.jumpPage 回传给 EpubReaderActivity 落点。
    GO_TO_PAGE,
    AUTO_PAGE_TURN,
    SHAKE_PAGE_TURN,   // 晃动翻页(e39p1 MXC6655XA, 仅本板支持): 确认键切换 开/关
    DARK,              // [2026-11-23 用户指令"深色做成记忆开关"] 深色(阅读反色): 确认键切换
                       //   开/关, 持久化 SETTINGS.readerDarkMode 并立即应用(与 TXT 菜单同款;
                       //   反色状态限定在阅读会话内, 退出阅读自动恢复白底)。
    ROTATE_SCREEN,
    BOOKMARKS,
    TOGGLE_BOOKMARK,
    SCREENSHOT,
    GO_HOME,
    DELETE_CACHE,
    DICTIONARY
  };

  // 菜单项: 本 Activity 与匿名命名空间的自由函数 drawMenuList 共用, 故置于 public(与 TXT 菜单同款)。
  //   [2026-10-19] 曾置于 private → drawMenuList 报 "'struct MenuItem' is private within this context"。
  struct MenuItem {
    MenuAction action;
    StrId labelId;
  };

  explicit EpubReaderMenuActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const std::string& title,
                                  const uint32_t readingSeconds, const int currentPage, const int totalPages,
                                  const int bookProgressPercent, const uint8_t currentOrientation,
                                  const uint8_t currentAutoTurnOption, const bool hasFootnotes,
                                  const bool pageCountEstimated);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool handleHomeGesture() override;

 private:
  static std::vector<MenuItem> buildMenuItems(bool hasFootnotes);
  void closeCancelled();
  // 菜单底层绘制体(标题 + 进度 + 列表 + 按键提示), 供 render() 在 PageJumpPopup 弹出时作为背景重绘使用。
  void paintUnderlyingContent();

  // Fixed menu layout
  const std::vector<MenuItem> menuItems;

  int selectedIndex = 0;

  ButtonNavigator buttonNavigator;
  OptionPopup optionPopup;
  PageJumpPopup pageJumpPopup;  // 自动翻页数字输入弹框(截图同款: 0-9 + OK + 4 行提示 + 范围 2-60)
  // [2026-11-12 用户指令] GO_TO_PAGE 延迟提交暂存: 弹窗 onComplete(Confirm 按下帧)只记页码
  //   不 finish, 等 loop() 的 popupClosing 吞掉 OK 键【释放】后(见 loop 内 pendingJumpPage_
  //   结束点)才带结果结束菜单 —— 否则释放落回阅读器被 wasReleased(Confirm) 误读, 菜单自动重开。
  //   -1 = 无待提交跳页。
  int pendingJumpPage_ = -1;
  // True while the button press that closed the popup is still held; its release
  // must not fall through to the menu's own Back/Confirm handlers.
  bool popupClosing = false;
  std::string title = "Reader Menu";
  uint8_t pendingOrientation = 0;  // 实际枚举值(PORTRAIT/INVERTED), 非列表索引(见下方 orientationValues 说明)
  uint8_t selectedPageTurnOption = 0;  // 自动翻页间隔(秒): 0=关, 2..60=每 N 秒翻页
  // [2026-09-29] 阅读方向仅保留 竖屏 / 反转(竖屏180) 两项。
  //   pendingOrientation 存实际枚举值(不再存列表索引): 若存索引, 砍掉横屏后索引 1 会被误写成 LANDSCAPE_CW。
  //   orientationValues 与 orientationLabels 一一对应, UI 高亮/回传时做 索引↔值 换算。
  const std::vector<StrId> orientationLabels = {StrId::STR_PORTRAIT, StrId::STR_ORIENTATION_INVERTED};
  const std::vector<uint8_t> orientationValues = {
      static_cast<uint8_t>(CrossPointSettings::ORIENTATION::PORTRAIT),
      static_cast<uint8_t>(CrossPointSettings::ORIENTATION::INVERTED)};
  // 自动翻页右侧值文本缓冲(关→OFF; 否则 "N秒"), 供 drawList 的 value 回调返回 const char* 时临时持有。
  mutable std::string autoTurnValueText_;
  int currentPage = 0;
  int totalPages = 0;
  // [2026-10-27] 索引是否仍在建(状态栏页码带 ~ 估算态): 决定菜单底部是否显示"~ 含义"注脚。
  bool pageCountEstimated_ = false;
  int bookProgressPercent = 0;
  // [2026-10-19] 本书累计阅读秒数(已落盘 + 本次会话), 三列统计第一列"Time"用(与 TXT/PDF 菜单一致)。
  uint32_t readingSeconds = 0;
};
