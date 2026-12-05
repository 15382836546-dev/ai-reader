#pragma once

// [2026-11-17 e39p1_preview] 编译期首页分流:
//   · 只有 [env:e39p1_preview] 带 -DE39P1_PREVIEW_HOME=1 → HomeActivity 别名到独立预览首页;
//   · 其它 env 走下面原来的 HomeActivity 定义, 一行逻辑都不改。
//   HomePreviewActivity 的构造签名/虚函数/静态 resetPersistedSelection 与原类一致,
//   ActivityManager.cpp 与 main.cpp 里的调用点无需任何 #ifdef。
#ifdef E39P1_PREVIEW_HOME
#include "HomePreviewActivity.h"  // HomePreviewActivity: 预览环境专用首页
using HomeActivity = HomePreviewActivity;
#else

#include <functional>
#include <vector>

#include "./FileBrowserActivity.h"
#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

struct RecentBook;
struct Rect;

class HomeActivity final : public Activity {
  ButtonNavigator buttonNavigator;
  int selectorIndex = 0;
  bool firstRenderDone = false;
  bool hasOpdsServers = false;
  // Home can be entered while Back is still held (e.g. leaving Settings with
  // Back): ignore that stale release until a fresh press is seen here.
  bool backPressSeen = false;
  // Same guard for Confirm (2026-09-05): BootLockActivity unlock ends with a
  // Confirm press, then goHome() swaps in this activity while the finger is
  // still down. The release edge would land on Home's first loop() and
  // immediately activate menu slot 0 ("Book" -> recent books picker). Ignore
  // the stale release until a fresh Confirm press is seen in this activity.
  bool confirmPressSeen = false;
  std::vector<RecentBook> recentBooks;
  const HomeMenuItem initialMenuItem;

  // [2026-10-08] 开机 SD 未就绪时的「首页后台轮询」状态
  //   【背景】开机那一刻 SD 卡常常还没应答 ACMD41(卡上电初期未就绪, 表现为 0x107),
  //     setup() 里那一次 Storage.begin() 会失败 → APP_STATE/RECENT_BOOKS 没读进来 →
  //     首页"继续阅读"一片空白, 而卡往往在几百 ms~几 s 之后就好了。
  //   【做法】不阻塞开机: 进首页后在 loop() 里每 500ms 试挂一次, 最多 5 次;
  //     一旦挂上就补读 SD 后端 store 并重绘首页(见 HomeActivity.cpp 的同名函数)。
  unsigned long sdPollLastMs = 0;  // 上次尝试的 millis(); 由 onEnter() 填初值
  int sdPollAttempts = 0;          // 本实例已尝试次数(达到上限即置 sdPollGaveUp)
  void pollSdCardInBackground(int maxBooks);

  // 进程级"已放弃"标志。
  //   为什么必须是 static: ActivityManager::goHome() 每次都 make_unique 一个全新
  //   HomeActivity, 上面两个普通成员一定重置为 0 —— 那样用户每回一次首页就要再冻 5 次
  //   (每次失败约 3s, 合计十几秒)。设成 static 后"5 次都失败"的结论在整个开机周期里
  //   只下一次。之后若用户插入了卡, 由 Activity::requireSdCard() 的按需挂载兜底。
  static bool sdPollGaveUp;

  // 跨 HomeActivity 实例保持的选中位置(本开机周期内, 作为 NVS 持久化的二级回退)。
  // 为什么必须是 static: ActivityManager::goHome() 每次都是 make_unique<HomeActivity>(...) 造一个
  // 全新对象, 上面那个普通成员 selectorIndex 一定从 0 重新开始 —— 这正是"跳到别的页面再回来,
  // 选择框跑回历史书籍第一本"的根因。把它存在实例之外, 才能在 onExit 记住、onEnter 恢复。
  // [2026-10-14] 跨重启/断电的持久化已改由 NVS("homesel" 键)承担(见 NvsStore::get/setHomeSelectedIndex),
  //   本静态变量仅作"NVS 无记录时"的当次开机回退, 不再作为跨重启的真相来源。
  static int lastSelectorIndex;

  // Convert HomeMenuItem to the fixed 4-button menu index (used in onEnter).
  // [2026-09-04 临时改动 2x2] 首页工具栏临时精简为 4 项(2 列 x 2 行)。
  // Layout: [0]Book [1]Folders [2]Settings [3]Cloud
  //   原 6 项布局(3 列 x 2 行)为: [0]Return Reading [1]Folder [2]Scan QR
  //                              [3]Phone Push [4]Upgrade/APP [5]Settings
  //   Scan QR 与 Upgrade/APP 本次隐藏, 点名这两个时一律回落到 0(Book), 不会越界。
  static int menuItemToIndex(HomeMenuItem item, bool /*hasOpdsUrl*/) {
    if (item == HomeMenuItem::RETURN_TO_READING) return 0;  // Book
    if (item == HomeMenuItem::FILE_BROWSER) return 1;       // Folders
    if (item == HomeMenuItem::SETTINGS_MENU) return 2;      // Settings
    if (item == HomeMenuItem::PHONE_PUSH) return 3;         // Cloud
    return 0;  // Scan QR / Upgrade App 等已隐藏项 -> 回落到第 0 格
  }

  // Convert fixed 4-button menu index to HomeMenuItem (used in loop)
  static HomeMenuItem indexToMenuItem(int idx, bool /*hasOpdsUrl*/) {
    switch (idx) {
      case 0: return HomeMenuItem::RETURN_TO_READING;  // Book
      case 1: return HomeMenuItem::FILE_BROWSER;       // Folders
      case 2: return HomeMenuItem::SETTINGS_MENU;      // Settings
      case 3: return HomeMenuItem::PHONE_PUSH;         // Cloud
      default: return HomeMenuItem::NONE;
    }
  }
  void onSelectBook(const std::string& path);
  void onFileBrowserOpen();
  // [2026-10-23] 原 onRecentsOpen() 已删除(死代码 + RecentBooksActivity 已合并, 见 HomeActivity.cpp 注释)。
  void onSettingsOpen();
  void onFileTransferOpen();
  void onOpdsBrowserOpen();

  int getMenuItemCount() const;
  void loadRecentBooks(int maxBooks);

 public:
  explicit HomeActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                        HomeMenuItem initialMenuItemValue = HomeMenuItem::NONE)
      : Activity("Home", renderer, mappedInput), initialMenuItem(initialMenuItemValue) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isHomeActivity() const override { return true; }

  // [2026-10-16] 非 Silent 启动(关机再开机/深睡唤醒)时由 main.cpp setup() 调用:
  //   把首页选中项记忆清回默认 Book(下标 0), 保证开机默认选中 Book, 与 Portrait 时行为一致。
  //   【作用】清两级记忆: NVS("homesel") 写 0 + 静态 lastSelectorIndex 归 0, 下次 onEnter 恢复成 Book。
  //   【为什么】首页选中项自 2026-10-14 起持久化到 NVS(onEnter 恢复), 本意是静默重启(同次开机周期)
  //   后仍选中原项(如 Cloud); 但 NVS 掉电不丢, 导致冷启动也恢复"上次点过的项"(如 Settings) ——
  //   用户要求开机默认 Book。Silent 重启路径不清, 保留静默重启恢复能力。
  //   【入参】无。【返回值】无。幂等: 重复调用只是重复写 0, 无副作用。
  static void resetPersistedSelection();
};

#endif  // !E39P1_PREVIEW_HOME
