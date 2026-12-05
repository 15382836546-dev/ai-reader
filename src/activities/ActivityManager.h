#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cassert>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "GfxRenderer.h"
#include "MappedInputManager.h"
#include "util/ScreenshotInfo.h"

class Activity;    // forward declaration
class RenderLock;  // forward declaration
class BootLockActivity;  // forward declaration(goToBootLock 构造用)

enum class HomeMenuItem { NONE, FILE_BROWSER, RECENTS, OPDS_BROWSER, FILE_TRANSFER, SETTINGS_MENU, RETURN_TO_READING, SCAN_QR_TRANSFER, PHONE_PUSH, UPGRADE_APP };

// [2026-10-23] 阅读器"来源界面"枚举 —— 取代此前两个布尔(readerLaunchedFromFileBrowser_ /
//   readerLaunchedFromRecentBooks_)。原因: 「最近阅读」曾有两个界面, 选中样式完全不同
//   (RecentBooksPickerActivity 黑底反白 / RecentBooksActivity 线框+图标), 共用一个 bool 导致
//   "从 Picker 打开书后返回落到 List"的样式突变(用户 10-23 反馈)。现两界面已合并为
//   RecentBooksPickerActivity(黑底反白, 唯一实现), 来源只需三态。
enum class ReaderOrigin : uint8_t {
  None = 0,     // 其它入口(Home 继续阅读挂件 / PhonePush / Web / KOReader 同步)→ 回主页
  FileBrowser,  // 文件浏览器打开 → 回文件浏览器并定位到本书目录
  RecentBooks,  // 最近阅读(RecentBooksPickerActivity)打开 → 回该选择器
};

/**
 * ActivityManager
 *
 * This mirrors the same concept of Activity in Android, where an activity represents a single screen of the UI. The
 * manager is responsible for launching activities, and ensuring that only one activity is active at a time.
 *
 * It also provides a stack mechanism to allow activities to launch sub-activities and get back the results when the
 * sub-activity is done. For example, the WebServer activity can launch a WifiSelect activity to let the user choose a
 * wifi network, and get back the selected network when the user is done.
 *
 * Main differences from Android's ActivityManager:
 * - No onPause/onResume, since we don't have a concept of background activities
 * - onActivityResult is implemented via a callback instead of a separate method, for simplicity
 */
class ActivityManager {
  friend class RenderLock;

 protected:
  GfxRenderer& renderer;
  MappedInputManager& mappedInput;
  std::vector<std::unique_ptr<Activity>> stackActivities;
  std::unique_ptr<Activity> currentActivity;

  // [2026-10-23 修正] 标记"本次阅读器会话是从哪个界面打开的"。供 ReaderUtils::
  //   handleBackNavigation 在短按 Back 时精确回到来处, 也供阅读器 onExit 静默重启前
  //   选择续进记录类型(NVS reopen_type):
  //     FileBrowser  → type=7 → 回文件浏览器并定位到本书目录;
  //     RecentBooks  → type=8 → 回最近阅读选择器(RecentBooksPickerActivity);
  //     None        → type=9 → 回主页。
  //   每次 goToReader() 时由 origin 参数写入, 其它入口保持默认 None。
  //   注: 采用枚举而非两个 bool —— 「最近阅读」有两个界面, 选中样式不同(黑底 vs 线框),
  //   布尔无法区分(详见文件头 ReaderOrigin 注释)。
  ReaderOrigin readerOrigin_ = ReaderOrigin::None;
  // [2026-11-30 EPUB 开书必重启] goToReader 的 fromEntryRestart 参数落 here: true = 本次
  //   进书是"静默重启回来的重开", ReaderActivity 进书堆闸跳过(防无限重启循环, 见
  //   readerEntryRestarted() 注释)。每次 goToReader 都由参数重写, 无残留。
  bool readerEntryRestarted_ = false;

  void exitActivity(const RenderLock& lock);

  // Pending activity to be launched on next loop iteration
  std::unique_ptr<Activity> pendingActivity;
  enum class PendingAction { None, Push, Pop, Replace };
  PendingAction pendingAction = PendingAction::None;

  // Task to render and display the activity
  TaskHandle_t renderTaskHandle = nullptr;
  static void renderTaskTrampoline(void* param);
  [[noreturn]] virtual void renderTaskLoop();

  // 跨核标志: 渲染任务执行期间(含 preRenderHook 上电 begin + render + overlay)为 true,
  // 主循环空闲断屏(main.cpp:1351)读取它, 渲染途中不冻结屏幕 —— 否则长渲染(如 PDF 首页全解 36s)
  // 会被 3s 空闲计时在 decode 完成前冻结, 用户永远看不到本帧。渲染结束后置 false, 空闲计时照常触发 frozen。
  std::atomic<bool> rendering_{false};

  // Set by requestUpdateAndWait(); read and cleared by the render task after render completes.
  // Note: only one waiting task is supported at a time
  TaskHandle_t waitingTaskHandle = nullptr;

  // Mutex to protect rendering operations from race conditions
  // Must only be used via RenderLock
  SemaphoreHandle_t renderingMutex = nullptr;

  // Whether to trigger a render after the current loop()
  // This variable must only be set by the main loop, to avoid race conditions
  std::atomic<bool> requestedUpdate{false};

  // 覆盖层绘制钩子(见 setOverlayDrawHook);renderTaskLoop 在 currentActivity 渲染后调用
  std::function<void(GfxRenderer&)> overlayDrawHook_;

  // 预渲染钩子(见 setPreRenderHook);renderTaskLoop 在 currentActivity 渲染【前】调用,
  // 用于"断电节能"时在绘制内容之前先给屏幕上电(否则 display.begin 清屏会把刚画的内容抹掉)。
  std::function<void()> preRenderHook_;

 public:
  explicit ActivityManager(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : renderer(renderer), mappedInput(mappedInput), renderingMutex(xSemaphoreCreateMutex()) {
    assert(renderingMutex != nullptr && "Failed to create rendering mutex");
    stackActivities.reserve(10);
  }
  ~ActivityManager() { assert(false); /* should never be called */ };

  void begin();
  void loop();

  // Will replace currentActivity and drop all activities on stack
  void replaceActivity(std::unique_ptr<Activity>&& newActivity);

  // goTo... functions are convenient wrapper for replaceActivity()
  void goToFileTransfer(bool autoConnectWifi = false);
  void goToPhonePush();
  void goToUpdate();
  // [2026-08-22] SyncAppActivity("Sync / App" 二级页): 首页 6 格菜单第 5 格(Sync/App) 与
  // QRCodeActivity 内的"App Download / Pairing / Bluetooth Setup"行均跳到此页。
  void goToSyncApp();
  // [导航记录 2026-09-22] focusIndex: 静默重启恢复时由路由块传入, 进入设置后自动跳转到该列表项;
  //   普通进入默认 -1, 用默认首项。无参调用保持旧行为。
  void goToSettings(int focusIndex = -1);
  // [2026-11-10 传书/扫码退出回设置] 以"设置列表(定位到 focusIndex)为栈底 + 子页为栈顶"组合启动。
  //   供 main.cpp setup() 静默重启 reopen 路由(reopenType 3/4/5 传书 + 14/15 扫码)使用:
  //   子页 finish() 弹栈自然回到设置页并停在 focusIndex 项 —— 修复"入口静默重启后单 Activity
  //   上栈, 退出弹空栈落主页"(FLASH_SOFT_DU 下传书/扫码页退出为就地回收, 不再经重启路由回设置)。
  //   仅限 setup() 路由环境(此刻 currentActivity 为空)调用; 其它环境退化为 replace 语义保底。
  //   注意: 栈底更下方仍会由 main.cpp 的 ensureHomeAtStackBottom() 合成 Home, 返回链终点不变。
  void launchOverSettings(std::unique_ptr<Activity>&& top, int focusIndex);
  void goToBookDownloadTest();
  void goToFileBrowser(std::string path = {});
  // [2026-10-23 合并] 「最近阅读」的**唯一**入口(RecentBooksPickerActivity, 整行黑底反白)。
  //   原 goToRecentBooks()(RecentBooksActivity, 线框+图标)随该类一并删除, 全部调用点改用本方法。
  void goToRecentBooksPicker();
  void goToBrowser();
  // [2026-09-23 修正] 打开阅读器。采用 replace 语义(销毁当前活动、清空栈), 不把父活动常驻在栈内 ——
  //   否则大书(EPUB 数百 spine)加载时父活动白占的堆会触发 OOM, 在 -fno-exceptions 下 new 失败 →
  //   std::terminate() → panic_abort → 重启(实测 Harry Potter 大 EPUB 即此崩溃)。
  //   origin: 本次会话的"来源界面"(见文件头 ReaderOrigin 枚举)。阅读器 Back 与 onExit 静默重启
  //   都按它精确回到来处:
  //     FileBrowser → goToFileBrowser(path) 重建文件浏览器并定位本书目录;
  //     RecentBooks → goToRecentBooksPicker() 回最近阅读选择器(黑底反白样式);
  //     None       → goHome() 回主页(长按 Back 恒回主页, 与来源无关)。
  //   其它入口默认 None。
  void goToReader(std::string path, bool allowFastInitialRefresh = false,
                  ReaderOrigin origin = ReaderOrigin::None,
                  bool fromEntryRestart = false);
  // [2026-10-23] 供 ReaderUtils::handleBackNavigation 与各阅读器 onExit 读取"本次会话来源界面"。
  ReaderOrigin readerOrigin() const { return readerOrigin_; }
  // [2026-11-30 EPUB 开书必重启] 本次 goToReader 是否为"静默重启回来的重开"(main.cpp
  //   reopen type 11/12/13 与 OOM 回阅读器路由传入 true)。ReaderActivity 进书堆闸据此
  //   跳过 —— EPUB 开书改为【每次都】跳板+静默重启(去掉了">60KB 直接打开"判断), 若
  //   重开后再过闸会无限重启(烧完重启预算被赶回主页); 该标记保证"开一次书只重启一次"。
  bool readerEntryRestarted() const { return readerEntryRestarted_; }
  // [2026-10-23] 供各阅读器 onExit 写 NVS 续进记录: 把来源界面映射为 reopen_type
  //   (7=文件浏览器 / 8=最近阅读 / 9=主页)。集中在此避免各阅读器各写一份映射。
  uint8_t readerReopenType() const;
  void goToSleep(bool fromTimeout = false, bool forPowerOff = false);
  void goToBoot();
  void goToBootLock();  // 开机密码锁屏(冷启动且有 NVS 密码时由 main.cpp 调用)

  // 延迟切换变体: 只调用 replaceActivity() 设置 pending,不立即消费。
  // 供"当前正处在某 Activity 的 loop() 调用栈内"的场景使用(如 WebServer 命令处理器),
  // 避免 goToSettings()/goToSleep() 那种"内部再调一次 loop() 立即消费 pending"导致
  // 仍在栈上的当前 Activity 被当场删除(use-after-free / delete-this)。pending 会由
  // 外层 ActivityManager::loop() 在本次 Activity::loop() 返回后安全消费。
  void requestGoToSettings();
  // [2026-08-22] SyncAppActivity 的延迟切换变体: 留给 HomeActivity::loop 内部按钮回调
  // 之外的场景(如 CMD:SYNC 串口指令)使用, 内部仅置 pending, 不立即消费。
  void requestGoToSyncApp();
  void requestGoToSleep();
  void goToFullScreenMessage(std::string message, EpdFontFamily::Style style = EpdFontFamily::REGULAR);
  void goToCrashReport();
  void goHome(HomeMenuItem initialMenuItem = HomeMenuItem::NONE);
  // [导航栈恢复兜底 2026-09-22] 静默重启恢复只重建了"栈顶活动"(Settings/VRCode/传书页/阅读器…),
  // 其下活动栈是空的(恢复路由用 replaceActivity/goToSettings, 会丢弃整条栈)。但本设备任何正常界面链
  // 的根都是 Home —— 为对齐"Home 永远是页面根"的语义, 在栈顶活动之下合成一个 HomeActivity 作为返回链终点,
  // 使 Back / Home 手势最终都落回主页。仅在恢复路径(Silent 分支)调用; 普通启动/深睡唤醒不触发, 保持原行为。
  // 注意: 合成的 Home 仅作结构兜底, 不调其 onEnter()(避免 onEnter 里的 recordNavigation 改写恢复用 navPath,
  //   以及 loadRecentBooks 等 SD IO 副作用); Settings 等活动的 Back 本就走 onGoHome 重建主页, 不会弹栈到这个
  //   合成 Home, 故无需初始化即可安全存在。
  void ensureHomeAtStackBottom();
  void gotoVRCodeActivity();
  // This will move current activity to stack instead of deleting it
  void pushActivity(std::unique_ptr<Activity>&& activity);

  // Remove the currentActivity, returning the last one on stack
  // Note: if popActivity() on last activity on the stack, we will goHome()
  void popActivity();

  bool preventAutoSleep() const;
  bool isReaderActivity() const;
  // 【作用】判断【当前顶层活动】本身是否为阅读器正文/开书加载器(只查 currentActivity, 不查活动栈)。
  //         供 e39p1_touch 底部按键提示条"点击合成按键"总开关使用: 阅读器正文不画提示条、
  //         底部 40px 属于正文, 必须关掉误触; 而阅读器 startActivityForResult() 压栈拉起的
  //         菜单 / 书签 / 章节选择等子界面自身画了提示条, 必须开启点击。
  // 【与 isReaderActivity() 的区别】后者 any_of(整栈), 阅读器正文压在栈底时即使顶层是菜单
  //         也返回 true —— 用于"是否从阅读器睡"/倾角晃动翻页通电是合理的, 但用于提示条点击
  //         开关会把全部阅读器子界面误关(2026-11-14 修复点)。
  // 【入参】无。
  // 【返回值】true = 顶层活动自身声明 isReaderActivity(); false = 否(含无当前活动)。
  bool currentActivityIsReaderBody() const;
  // 【作用】当前顶层画面是否应抑制提示条点击合成(2026-11-27 抽取: 判据由硬编码
  //         "isReaderBody 一刀切"改为画面自声明 Activity::suppressesHintBarTaps(),
  //         默认 = isReaderActivity() 保持旧行为; TXT 索引界面重写放行"退出"点击)。
  // 【入参】无。【返回值】true = 抑制(含无当前活动 → 关); false = 放行点击。
  bool currentActivitySuppressesHintBarTaps() const;
  // 返回当前活动名(仅日志用途,见 Activity::name)。用于睡前记录 resumeActivity。
  std::string currentActivityName() const;
  bool handleForcedRefresh();
  bool skipLoopDelay() const;
  ScreenshotInfo getScreenshotInfo() const;
  // 渲染任务是否正在执行(含上电 begin / render / overlay)。供主循环空闲断屏判断是否可冻结。
  bool isRendering() const { return rendering_.load(std::memory_order_relaxed); }

  // If immediate is true, the update will be triggered immediately.
  // Otherwise, it will be deferred until the end of the current loop iteration.
  void requestUpdate(bool immediate = false);

  // 全局覆盖层绘制钩子: 在 currentActivity 渲染完成后调用,用于在现有画面之上叠加弹窗/Toast。
  // 供 PhonePush 推送确认等"盖住当前画面"的轻量弹窗使用,避免为此单独起一个 Activity。
  // 回调内自行绘制并调用 renderer.displayBuffer() 提交;未设置则跳过(不影响正常渲染)。
  void setOverlayDrawHook(std::function<void(GfxRenderer&)> fn) { overlayDrawHook_ = std::move(fn); }

  // 预渲染钩子: 在 currentActivity 渲染【前】调用(无参), 用于在绘制内容之前先上电/复位屏幕。
  // 供"屏幕断电节能"使用: display.begin() 会清帧缓冲, 必须在 render() 画内容之前执行。未设置则跳过。
  void setPreRenderHook(std::function<void()> fn) { preRenderHook_ = std::move(fn); }

  // Trigger a render and block until it completes.
  // Must NOT be called from the render task or while holding a RenderLock.
  void requestUpdateAndWait();
};

extern ActivityManager activityManager;  // singleton, to be defined in main.cpp
