#pragma once

// ===========================================================================
// HomePreviewActivity.h — [env:e39p1_preview] 专用首页(3.98" 竖屏截图复刻)
// ---------------------------------------------------------------------------
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <string> / <vector>                 → std::string / std::vector(最近阅读列表内存副本)。
//   "activities/Activity.h"             → Activity 基类(onEnter/onExit/loop/render、
//                                          activityManager、renderer、mappedInput、requestUpdate、
//                                          requireSdCard、reloadSdBackedStores)、
//                                          HomeMenuItem 枚举(ActivityManager.h 传递进来的初始焦点)、
//                                          GfxRenderer / MappedInputManager / RenderLock 类型。
//   "RecentBooksStore.h"                → RecentBook 结构体(path/title/author/coverBmpPath/progress)、
//                                          RECENT_BOOKS 单例(getBooks/isMissing/pruneMissing)。
//   "util/ButtonNavigator.h"            → ButtonNavigator(方向键按下 + 长按连发统一导航)。
//
// 【编译期隔离】本文件整体包在 #ifdef E39P1_PREVIEW_HOME 内:
//   · 只有 [env:e39p1_preview] 带该宏, HomeActivity.h 会把 HomeActivity 别名到本类;
//   · 其它 env 完全不声明本类, 也不编入本类实现, 原首页行为零改动。
// ===========================================================================

#ifdef E39P1_PREVIEW_HOME

#include <string>
#include <vector>

#include "RecentBooksStore.h"
#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

struct Rect;

class HomePreviewActivity final : public Activity {
  // 最近阅读列表的内存快照(与 RecentBooksPickerActivity 同源: RECENT_BOOKS)。
  std::vector<RecentBook> recentBooks_;

  // 选择光标: 0=正在读卡片, 1..4=书籍/文件夹/云端/设置, 5..6=最近阅读卡片。
  int selectorIndex_ = 0;
  // 截图初态不带选中框; 用户一动方向键/触摸按下才显示光标, 保证首屏与截图一致。
  bool selectionVisible_ = false;

  bool firstRenderDone_ = false;
  // 跨 Activity 残留的按键释放沿守卫(BootLock 解锁/上一页 Back 返回时手指未松开)。
  bool backPressSeen_ = false;
  bool confirmPressSeen_ = false;

  // SD 后台重挂: main.cpp 把 SD 挂载推迟给首页, 本页必须保留兜底轮询,
  // 否则预览固件开机时若卡未就绪, recentBooks_ 永远为空且字体不扫描。
  unsigned long sdPollLastMs_ = 0;
  int sdPollAttempts_ = 0;

  void loadRecentBooks();
  void pollSdCardInBackground();

  // 可导航槽位数 = 1(正在读) + 4(功能按钮) + min(2, 最近阅读本书数)。
  int getSlotCount() const;
  bool isSlotEnabled(int slot) const;
  Rect slotRect(int slot) const;
  void moveSelection(bool forward);
  void activateSlot(int slot);
  void openBook(const std::string& path);
  void openCloud();

  void drawBattery();
  void drawCurrentBook();
  void drawMenuButtons();
  void drawRecentSection();

  ButtonNavigator buttonNavigator;

 public:
  // 【作用】构造预览首页; 签名与原 HomeActivity 完全一致, HomeActivity.h 的别名才能无缝替换。
  // 【入参】renderer — 渲染器引用; mappedInput — 输入映射引用;
  //         initialMenuItemValue — 调用方指定的初始功能按钮(本预览页只用来定位四按钮焦点, NONE=保持默认)。
  // 【返回值】无(构造函数)。
  explicit HomePreviewActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                               HomeMenuItem initialMenuItemValue = HomeMenuItem::NONE)
      : Activity("HomePreview", renderer, mappedInput), initialMenuItem_(initialMenuItemValue) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isHomeActivity() const override { return true; }

  // 【作用】main.cpp 非静默启动时调用的"首页选中记忆清零"钩子; 预览页自身不持久化 NVS 选择项,
  //         这里保留静态接口只为编译兼容(签名必须与 HomeActivity 一致)。
  // 【入参】无。【返回值】无。
  static void resetPersistedSelection();

 private:
  const HomeMenuItem initialMenuItem_;
};

#endif  // E39P1_PREVIEW_HOME
