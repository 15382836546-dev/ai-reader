#pragma once
#include <I18n.h>

#include <cstdint>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "components/OptionPopup.h"
#include "components/PageJumpPopup.h"
#include "util/ButtonNavigator.h"

// PdfReaderMenuActivity —— PDF 阅读器短按确认键弹出的菜单(截图同款)
//
// 【与 EPUB 菜单的关系】界面范式复用 EpubReaderMenuActivity(OptionPopup + ButtonNavigator),
//   但布局按 PDF 参考截图自绘, 不再用通用 drawHeader/drawList:
//   · 书名标题: 左对齐、字号放大、顶部留透气边距
//   · 顶部三列统计: 时长(本书累计) / 全本(进度%) / 章节(当前页/总页), 标签与数值分两行居中
//   · 统计区与菜单区之间加水平分隔线
//   · 七项菜单: 蓝牙 / 自动翻页 / 章节 / 跳转 / 设为壁纸 / 设为封面 / 退出阅读
//   · 选中行圆角黑底反白(本 Activity 自绘, 与参考截图一致)
//
// 【结果回传】多数动作复用工程通用的 MenuResult(action, orientation, pageTurnOption):
//   · action       —— 选中的菜单动作(见 MenuAction)
//   · pageTurnOption —— 自动翻页间隔索引(0=OFF,1=1,2=3,3=6,4=12 页/分), 即使取消也回传当前值
//   · orientation  —— PDF 阅读器无旋转概念, 恒为 0
//   GO_TO 跳转页单独回传 PageResult{page}，由父 Activity 直接跳转到指定页。
class PdfReaderMenuActivity final : public Activity {
 public:
  // 菜单动作(与截图七项一一对应)
  enum class MenuAction {
    BLUETOOTH,        // 蓝牙(本固件不支持, 仅提示)
    AUTO_PAGE_TURN,   // 自动翻页(弹 OptionPopup 选间隔, 不立即结束菜单)
    SHAKE_PAGE_TURN,  // 晃动翻页(e39p1 MXC6655XA, 仅本板支持): 确认键切换 开/关
    CHAPTER,          // 章节(PDF 无大纲, 弹"无章节"提示)
    GO_TO,            // 跳转(弹 PageJumpPopup 数字输入页码)
    SET_AS_WALLPAPER, // 设为壁纸(当前页存为 SleepActivity 背景)
    SET_AS_COVER,     // 设为封面(同壁纸, 临时实现)
    EXIT_READING      // 退出阅读(回到首页)
  };

  // 菜单项: 本 Activity 与自由函数 drawMenuList 共用, 故置于 public(否则自由函数无法命名该私有嵌套类型)。
  struct MenuItem {
    MenuAction action;
    StrId labelId;
  };

  explicit PdfReaderMenuActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const std::string& title,
                                 const uint32_t readingSeconds, const int bookProgressPercent, const int currentPage,
                                 const int totalPages, const uint8_t currentAutoTurnOption);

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
  //   范式同 SettingsActivity::paintUnderlyingContent() / TxtReaderMenuActivity::paintUnderlyingContent()。
  void paintUnderlyingContent();

  // 固定菜单项(构造时按序生成)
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
  uint8_t selectedAutoTurnOption = 0;
};
