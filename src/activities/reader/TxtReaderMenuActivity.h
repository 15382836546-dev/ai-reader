#pragma once
#include <I18n.h>
#include <CrossPointSettings.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "components/OptionPopup.h"
#include "components/PageJumpPopup.h"
#include "util/ButtonNavigator.h"

// TxtReaderMenuActivity —— TXT 阅读器短按确认键弹出的菜单(截图同款: 三列统计 + 自绘列表)
//
// 【与 PDF 菜单的关系】界面范式(标题 + 三列统计 + 分隔线 + 自绘圆角黑底选中列表)复用
//   PdfReaderMenuActivity 的布局, 但菜单项按 TXT 需求裁剪: 蓝牙 / 章节 / 字体设置 / 下划线 不添加,
//   其余按截图保留: 自动翻页 / 书签 / 跳转 / 重建索引 / 行距段距 / 深色 / 阅读方向, 并补"退出阅读"。
//   布局与触摸命中严格对齐(行高 = listRowHeight)。
//
// 【结果回传】复用工程通用 MenuResult(action, orientation, pageTurnOption, lineSpacing):
//   · action           —— 选中的菜单动作(见 MenuAction)
//   · orientation      —— 阅读方向(即使取消也回传当前值, 等同不改)
//   · pageTurnOption   —— 自动翻页间隔索引(0=OFF,1=1,2=3,3=6,4=12 页/分)
//   · lineSpacing      —— 行距档位([2026-11-26 行距改倍数制] 0..6 倍数档 1.0(默认)/1.1/1.2/1.3/1.45/1.6/1.75);
//                         由父 Activity 写入 SETTINGS.lineSpacingPct(档位索引)
//   GO_TO 跳转页单独回传 PageResult{page}(1-based), 由父 Activity 直接跳转。
//   DARK / BOOKMARKS / REBUILD_INDEX / EXIT_READING 走 action, 由父 Activity 分发。
class TxtReaderMenuActivity final : public Activity {
 public:
  // 菜单动作(与截图项一一对应)
  enum class MenuAction {
    AUTO_PAGE_TURN,  // 自动翻页(弹 OptionPopup 选间隔, 不立即结束菜单)
    SHAKE_PAGE_TURN,  // 晃动翻页(e39p1 MXC6655XA, 仅本板支持): 确认键切换 开/关
    BOOKMARKS,       // 书签(回传 action, 父 Activity 打开书签列表页)
    GO_TO,           // 跳转(弹 PageJumpPopup 数字输入页码, 完成后回传 PageResult)
    // [2026-11-25 用户指令] 文字设置(Kindle 式面板): 大小(当前字体支持的字号)+版式(行距/段距/对齐/
    //   页边距)。确认键结束菜单回传 MenuResult{TEXT_SETTINGS}, 由 TxtReaderActivity 拉起
    //   TextSettingsPanelActivity; 面板回传 TextSettingsResult{layoutChanged} 触发一次性重排。
    TEXT_SETTINGS,
    REBUILD_INDEX,   // 重建索引(回传 action, 父 Activity 删除 index.bin 并重跑首开全量建索引流程, 见 TxtReaderActivity::rebuildIndexFull)
    // [2026-10-29] 隐藏"额外段落间距"(EXTRA_SPACING): 用户要求从阅读器菜单移除该项(仅隐藏, 字段保留);
    //   对应 push / getItemValue case / 处理分支 / 父级 switch case 均已注释; 真正生效处见
    //   CrossPointSettings::readerRenderSpec 对 extraParagraphSpacing 的注释(该值已关闭 → 不生效)。
    // EXTRA_SPACING,   // 行距段距(弹 OptionPopup 选 紧/常/宽, 不立即结束菜单)
    DARK,            // 深色(阅读反色, 选中即切换并回传 action, 父 Activity 取反 readerDarkMode)
    ORIENTATION,     // 阅读方向(弹 OptionPopup 选 竖屏/横屏CW/竖屏180/横屏CCW)
    EXIT_READING     // 退出阅读(回到首页)
  };

  // 菜单项: 本 Activity 与自由函数 drawMenuList 共用, 故置于 public。
  struct MenuItem {
    MenuAction action;
    StrId labelId;
  };

  explicit TxtReaderMenuActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const std::string& title,
                                 const uint32_t readingSeconds, const int bookProgressPercent, const int currentPage,
                                 const int totalPages, const uint8_t currentOrientation,
                                 const uint8_t currentAutoTurnOption, const uint8_t currentDarkMode,
                                 const uint8_t currentLineSpacing,
                                 const bool pageCountEstimated);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool handleHomeGesture() override;

 private:
  static std::vector<MenuItem> buildMenuItems();
  void closeCancelled();

  // [2026-09-19 修复 popup 白底] 抽出菜单底层绘制体(标题 + 三列统计 + 分隔线 + 列表 + 按键提示),
  //   不含 displayBuffer, 供 render() 在 OptionPopup / PageJumpPopup 弹出时作为背景重绘使用。
  //   这样弹框激活时, 即使 framebuffer 已被写成白色, 也能在叠加弹框之前先画回菜单内容,
  //   弹框之外仍是菜单画面(背景保留, 非全白)。范式同 SettingsActivity::paintUnderlyingContent()。
  void paintUnderlyingContent();

  // 右侧值文案(自动翻页/行距/方向/深色 在列表右侧显示当前值)
  const char* getItemValue(MenuAction action) const;

  const std::vector<MenuItem> menuItems;

  int selectedIndex = 0;

  ButtonNavigator buttonNavigator;
  OptionPopup optionPopup;
  PageJumpPopup pageJumpPopup;
  // 关闭弹窗的那一下按键仍按住时, 其释放不能穿透到菜单自身的 Back/Confirm 处理。
  bool popupClosing = false;

  std::string title = "Reader Menu";
  uint32_t readingSeconds = 0;
  int bookProgressPercent = 0;
  int currentPage = 0;
  int totalPages = 0;
  // [2026-10-27] 索引是否仍在建(状态栏页码带 ~ 估算态): 决定菜单底部是否显示"~ 含义"注脚。
  bool pageCountEstimated_ = false;
  uint8_t pendingOrientation = 0;  // 实际枚举值(PORTRAIT/INVERTED), 非列表索引
  uint8_t selectedAutoTurnOption = 0;
  uint8_t selectedDarkMode = 0;
  uint8_t selectedLineSpacing = 1;  // 默认 常(NORMAL)

  // 自动翻页右侧值文本缓冲(关→OFF; 否则 "Ns"/"N秒"), 供 getItemValue 返回 const char* 时临时持有。
  mutable std::string autoTurnValueText_;
  // 行距段距选项: 紧 / 常 / 宽(对应 CrossPointSettings::LINE_COMPRESSION TIGHT/NORMAL/WIDE)。
  const std::vector<StrId> spacingLabels = {StrId::STR_TIGHT, StrId::STR_NORMAL, StrId::STR_WIDE};
  // [2026-09-29] 阅读方向仅保留 竖屏 / 反转(竖屏180) 两项。pendingOrientation 存实际枚举值(非列表索引),
  //   orientationValues 与 orientationLabels 一一对应, UI 高亮/回传时做 索引↔值 换算。
  const std::vector<StrId> orientationLabels = {StrId::STR_PORTRAIT, StrId::STR_ORIENTATION_INVERTED};
  const std::vector<uint8_t> orientationValues = {
      static_cast<uint8_t>(CrossPointSettings::ORIENTATION::PORTRAIT),
      static_cast<uint8_t>(CrossPointSettings::ORIENTATION::INVERTED)};
};
