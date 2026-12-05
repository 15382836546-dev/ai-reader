#pragma once
#include <I18n.h>

#include <functional>
#include <string>
#include <vector>
#include <cstdint>  // [2026-12-01 性能插桩] uint32_t —— drawRecentBooksList 计时出参

#include "RecentBooksStore.h"
#include "activities/Activity.h"
#include "components/themes/BaseTheme.h"  // 提供 struct Rect(BaseTheme.h:12); 本头在 drawRecentBooksList(Rect) 声明中用到 Rect。
#include "util/ButtonNavigator.h"

// 【作用】首页 "Book" 按钮弹出的「最近阅读」选择器(全屏 Activity, 布局参考 SettingActivity:
//        顶部 drawHeader 标题栏 + 列表区(选中行=整行黑底圆角+白字反白) + 底部 drawButtonHints 标准按键提示)。
//        以列表列出最近打开过的图书(由 RecentBooksStore 自动记录),
//        导航选中某一本后按 Confirm 直接跳到对应阅读页; 按 Back 返回首页。
//        [2026-10-23 合并] 本类是「最近阅读」的**唯一**实现 —— 原 RecentBooksActivity(线框+图标样式,
//        首页 2026-09-04 精简为 4 格后其菜单入口已下线)被并入本类, 本类补齐了它的两项能力:
//        ① 长按 Confirm 删除书籍(长按 ≥1000ms → 确认框 → 从列表移除);
//        ② 触摸命中(点选/点开), 按本类自绘行高 kRowH 判定(不套用 drawList 的主题行高)。
//        选中样式沿用本类的"整行黑底反白"(与 SettingActivity 同款), 不再有线框+图标那一套。
// 【入参】renderer / mappedInput —— 同其它 Activity, 由 ActivityManager 注入。
// 【返回值】无(本身是 Activity 子类, 经 onSelectBook / onGoHome 触发后续页面切换)。
class RecentBooksPickerActivity final : public Activity {
 private:
  ButtonNavigator buttonNavigator;

  // 当前选中项下标(列表最前=最近阅读的一本)。
  size_t selectorIndex = 0;

  // 长按已触发(用于"从最近阅读中移除")时置位: 吞掉输入直到 Confirm 物理松开,
  //   避免松手那一下又触发"打开本书"。
  bool longPressFired = false;
  // [2026-12-01 字形预取·按页生命周期] 最近一次做过字形预取的页首行号(-1=未预取)。
  //   用户拍板的语义: 只背当前屏、翻页重背、退出释放 ——
  //   drawRecentBooksList 检测到页首变化时对本页可见行做一次 prewarm(堆闸门),
  //   onExit 调 releaseSdCardFontCaches(true) 整批归还(与阅读器退出同款, 持锁路径)。
  int prewarmedPageStart_ = -1;

  // 最近阅读列表(进入时从 RECENT_BOOKS 拷贝, 已跳过 SD 上缺失的文件)。
  std::vector<RecentBook> recentBooks;

  // 【作用】从全局 RecentBooksStore 拷贝最近书目到本 Activity 的 recentBooks。
  // 【入参】无。
  // 【返回值】无(结果写入成员 recentBooks)。
  void loadRecentBooks();

  // 【作用】弹出确认框询问是否把该书从最近阅读中移除; 用户确认后从 RECENT_BOOKS 删除并
  //        重新加载列表(选中项越界时回落到最后一项)。
  // 【入参】path —— 待移除书籍的完整路径; title —— 书籍标题(用于确认框副标题)。
  // 【返回值】无。
  void promptRemoveBook(const std::string& path, const std::string& title);

  // 【作用】按 SettingActivity::drawSettingsList 同款"选中/显示方式"绘制最近阅读列表:
  //        选中行 = 整行黑底圆角矩形 + 白字反白; 未选行 = 纯黑字、无边框。
  //        每行只显示书名(单行, NOTOSANS_14); 多页自动翻页 + 右侧滚动条。
  // 【入参】rect —— 列表绘制区(已扣除 header / buttonHints / 上下间距), x=0、width=整屏宽。
  // 【返回值】无(直接绘制到 renderer)。
  // [2026-12-01 性能插桩] 与 LyraTheme::drawList prof 同式的子段计时出参(可为 nullptr):
  //   trunc=truncatedText 截断测宽累计 / text=drawText 画字累计 / other=滚动条+选中行圆角底等。
  //   背景: 最近阅读页按方向键画帧实测 600~840ms(刷屏另有 ~590ms), 本页是自绘列表不走
  //   LyraTheme::drawList, 无现成 prof 日志, 先插桩取证再定优化方案。
  void drawRecentBooksList(Rect listRect, uint32_t* profTruncMs = nullptr, uint32_t* profTextMs = nullptr,
                           uint32_t* profOtherMs = nullptr);

 public:
  explicit RecentBooksPickerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("RecentBooksPicker", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
};
