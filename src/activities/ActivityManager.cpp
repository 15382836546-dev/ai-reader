#include "ActivityManager.h"

#include "util/TaskWatchdog.h"  // resetTaskWatchdogIfSubscribed(): requestUpdateAndWait 阻塞期间喂 loopTask 的 TWDT, 防长渲染饿死看门狗
#include <FontCacheManager.h>
#include <HalPowerManager.h>

#include <algorithm>

#include "OpdsServerStore.h"
#include "boot_sleep/BootActivity.h"
#include "boot_sleep/BootLockActivity.h"
#include "boot_sleep/SleepActivity.h"
#include "browser/OpdsBookBrowserActivity.h"
#include "home/CrashActivity.h"
#include "home/FileBrowserActivity.h"
#include "home/HomeActivity.h"
// [2026-10-23 合并] "home/RecentBooksActivity.h" 已删除 —— 「最近阅读」唯一实现为 RecentBooksPickerActivity。
#include "home/RecentBooksPickerActivity.h"
#include "network/CrossPointWebServerActivity.h"
#include "phonepush/CloudBookDownloadActivity.h"
#include "phonepush/PhonePushActivity.h"
#include "reader/ReaderActivity.h"
#include "settings/OpdsServerListActivity.h"
#include "settings/SettingsActivity.h"
#include "syncapp/SyncAppActivity.h"
#include "util/FullScreenMessageActivity.h"
#include "vrcode/VRCodeActivity.h"
#include "activities/syncapp/SystemUpdateActivity.h"              // SystemUpdateActivity(renderer, mappedInput)

static portMUX_TYPE activityManagerSpinlock = portMUX_INITIALIZER_UNLOCKED;

void ActivityManager::begin() {
#if defined(configNUM_CORES) && configNUM_CORES > 1
  constexpr BaseType_t renderTaskCore = 1;
#else
  constexpr BaseType_t renderTaskCore = 0;
#endif
  // Stack size [2026-09-07] 由 6144 抬至 12288:
  //   PDF 阅读器的解析链是本项目最深的一条 —— renderPage(帧 ~1KB) → 预解压 → collect
  //   (递归) → deref → getObjByNum → parseIndirectObject → parseValue, 每层都要放若干个
  //   Obj(std::string + 两个 vector)。在 6144 上实测直接把栈打穿: Backtrace 尾部
  //   |<-CORRUPTED、panic 原因行丢失、整机重启。抬到 12288 给约 2 倍余量。
  //   代价: 常驻多占 6KB DRAM(实测渲染期 free≈76KB, 付得起)。若后续内存吃紧, 可退回
  //   10240 —— lib/Pdf 侧已有栈守卫(freeStackBytes < 4KB 就放弃预解压), 不会再崩,
  //   只是碎片堆下可能渲染不出内容。
  //   [2026-09-09] 曾试抬到 16384 救"碎片堆下页内容流解压失败"(实机 HWM 只剩 1208B),
  //   已按用户要求撤回 —— 改为 PdfReaderActivity 在页渲染前释放 _prevFb(52KB) + 全刷切换:
  //   从根上给解码器腾出大块连续堆(不必走预解压深链), 不靠加大栈硬扛。
  xTaskCreatePinnedToCore(&renderTaskTrampoline, "ActivityManagerRender",
                          12288,              // Stack size (bytes)
                          this,               // Parameters
                          1,                  // Priority
                          &renderTaskHandle,  // Task handle
                          renderTaskCore  // Keep long renders/cover decodes off CPU 0's idle watchdog when available
  );
  assert(renderTaskHandle != nullptr && "Failed to create render task");
}

void ActivityManager::renderTaskTrampoline(void* param) {
  auto* self = static_cast<ActivityManager*>(param);
  self->renderTaskLoop();
}

void ActivityManager::renderTaskLoop() {
  while (true) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    rendering_.store(true, std::memory_order_relaxed);  // 标记"正在渲染": 主循环空闲断屏(main.cpp:1351)会跳过, 避免上电 begin / 长渲染途中冻结
    // 预渲染钩子: 绘制内容【前】调用(屏幕断电节能时, 在此先上电+复位, 避免 display.begin 清屏抹掉已画内容)。
    // 【死锁修复 2026-08-25】必须把 preRenderHook_(screenPowerOn→display.begin) 放在拿 renderingMutex【之前】。
    //   原因: SSD1680 的 BUSY 为 active-high, 屏 deep-sleep 后 BUSY 可能卡 HIGH, display.begin 内的
    //   EpdBus::waitBusy 会空转到硬超时(见 EpdBus.cpp, 上限 30s)。若此调用发生在持锁期间, 渲染任务会一直
    //   占着 renderingMutex, 而 loopTask 的 Pop 分支 RenderLock lock(portMAX_DELAY) 会死等这把锁 →
    //   5s 后 task_wdt 复位重启(实测复现: 下载失败断电→返回 FINISH→TWDT reboot)。
    //   移到拿锁之前后: 即便 begin 的 waitBusy 卡住, 渲染任务也不持锁, loopTask 的 Pop RenderLock 立即拿到锁继续,
    //   看门狗照常喂, 不再死锁。preRenderHook_ 不读 currentActivity, 不影响下方"拿锁后再 render"的 TOCTOU 保护。
    //   代价: 极罕见竞态(用户恰在 begin 的 ~1s 窗口内按 FINISH, begin 清帧缓冲 vs loopTask 的 clearScreen 同时写
    //   帧缓冲)——后果仅一帧画面错乱, 下一轮渲染即纠正, 墨水屏可接受。
    if (preRenderHook_) {
      preRenderHook_();
    }
    // Acquire the lock before reading currentActivity to avoid a TOCTOU race
    // where the main task deletes the activity between the null-check and render().
    RenderLock lock;
    if (currentActivity) {
      HalPowerManager::Lock powerLock;  // Ensure we don't go into low-power mode while rendering
      currentActivity->render(std::move(lock));
    }
    rendering_.store(false, std::memory_order_relaxed);  // 渲染完成: 本帧已提交显示, 后续空闲计时可正常触发 frozen
    // [2026-08-27 内存优化] 每 60s 打印一次 render 任务栈高水位, 指导后续缩栈。
    {
      static unsigned long lastHwmMs = 0;
      const unsigned long now = millis();
      if (now - lastHwmMs >= 60000) {
        lastHwmMs = now;
        LOG_INF("ACT", "render task stack HWM = %u bytes (configured = 12288)",
                (unsigned)uxTaskGetStackHighWaterMark(nullptr));
      }
    }
    // 覆盖层钩子: 在"当前 Activity 已渲染并提交"之后叠加绘制(弹窗/Toast),实现"盖住当前画面"而无需独立 Activity
    if (overlayDrawHook_) {
      overlayDrawHook_(renderer);
    }
    // Notify any task blocked in requestUpdateAndWait() that the render is done.
    TaskHandle_t waiter = nullptr;
    taskENTER_CRITICAL(&activityManagerSpinlock);
    waiter = waitingTaskHandle;
    waitingTaskHandle = nullptr;
    taskEXIT_CRITICAL(&activityManagerSpinlock);
    if (waiter) {
      xTaskNotify(waiter, 1, eIncrement);
    }
  }
}

void ActivityManager::loop() {
  if (currentActivity) {
    if (!currentActivity->isHomeActivity() && mappedInput.wasHomeGesture()) {
      if (currentActivity->handleHomeGesture()) {
        return;
      }
      goHome();
      return;
    }

    // Note: do not hold a lock here, the loop() method must be responsible for acquire one if needed
    currentActivity->loop();
  }

  while (pendingAction != PendingAction::None) {
    if (pendingAction == PendingAction::Pop) {
      RenderLock lock;

      if (!currentActivity) {
        // Should never happen in practice
        LOG_ERR("ACT", "Pop set but currentActivity is null; ignoring pop request");
        pendingAction = PendingAction::None;
        continue;
      }

      ActivityResult pendingResult = std::move(currentActivity->result);

      // Destroy the current activity
      exitActivity(lock);
      pendingAction = PendingAction::None;

      if (stackActivities.empty()) {
        LOG_DBG("ACT", "No more activities on stack, going home");
        lock.unlock();  // goHome may acquire its own lock
        goHome();
        continue;  // Will launch goHome immediately

      } else {
        currentActivity = std::move(stackActivities.back());
        // [e39p1 切换不黑闪 2026-10-14] 不再强制黑屏闪: 改为保留差分基准 _prevFb, 让被恢复 Activity 的首帧走
        //   LUT_SOFT 差分刷新(不闪)。clearScreen 仅把 RAM 帧缓冲填白(0xFF), 不触发刷屏; 新 Activity 的 render()
        //   会重绘覆盖。重活 Activity(ImageViewer/PhonePush/CloudBookDownload/WebServer/SystemUpdate/Xtc/Pdf/Epub...)
        //   退出时已在各自 onExit 里 ensurePrevFrameBuffer()+forceFullClearNext() 自行兜住残影, 此处不再二次 GC 全清。
        renderer.clearScreen(0xFF);     // RAM 填白(0xFF=白), 不刷屏; 等价于清场但不闪
        stackActivities.pop_back();
        // [2026-09-12] 出栈回上一 Activity 同样清一次性输入边沿: 刚把菜单(或子界面)关掉的那个松开沿
        //   不应泄漏给被恢复的阅读器, 否则阅读器会把它当成一次新输入(误翻页/误开菜单)。
        mappedInput.consumeInputEdges();
        // [2026-11-27 响应性修复] 同时清"阻塞期锁存"的按键沿: 阅读器排版/建索引期间采到的沿
        //   跨活动存活会泄漏给新界面(例如把阻塞窗口里按的返回键当成新界面的输入)。
        mappedInput.clearLatchedEdges();
        LOG_DBG("ACT", "Popped from activity stack, new size = %zu", stackActivities.size());
        // Handle result if necessary
        if (currentActivity->resultHandler) {
          LOG_DBG("ACT", "Handling result for popped activity");

          // Move it here to avoid the case where handler calling another startActivityForResult()
          auto handler = std::move(currentActivity->resultHandler);
          currentActivity->resultHandler = nullptr;
          lock.unlock();  // Handler may acquire its own lock
          handler(pendingResult);
        }

        // Request an update to ensure the popped activity gets re-rendered
        if (pendingAction == PendingAction::None) {
          requestUpdate();
        }

        // Handler may request another pending action, we will handle it in the next loop iteration
        continue;
      }

    } else if (pendingActivity) {
      // Current activity has requested a new activity to be launched
      RenderLock lock;

      if (pendingAction == PendingAction::Replace) {
        // Destroy the current activity
        exitActivity(lock);
        // Clear the stack
        while (!stackActivities.empty()) {
          stackActivities.back()->onExit();
          stackActivities.pop_back();
        }
      } else if (pendingAction == PendingAction::Push) {
        // Move current activity to stack
        stackActivities.push_back(std::move(currentActivity));
        LOG_DBG("ACT", "Pushed to activity stack, new size = %zu", stackActivities.size());
      }
      pendingAction = PendingAction::None;
      currentActivity = std::move(pendingActivity);
      // [e39p1 切换不黑闪 2026-10-14] 不再强制黑屏闪: 改为保留差分基准 _prevFb, 让新 Activity 的首帧走
      //   LUT_SOFT 差分刷新(不闪)。clearScreen 仅把 RAM 帧缓冲填白(0xFF), 不触发刷屏; 新 Activity 的 render()
      //   会重绘覆盖。重活 Activity(ImageViewer/PhonePush/CloudBookDownload/WebServer/SystemUpdate/Xtc/Pdf/Epub...)
      //   退出时已在各自 onExit 里 ensurePrevFrameBuffer()+forceFullClearNext() 自行兜住残影, 此处不再二次 GC 全清。
      renderer.clearScreen(0xFF);     // RAM 填白(0xFF=白), 不刷屏; 等价于清场但不闪

      // [2026-09-12] 切换活动后清掉一次性输入边沿: 触发本次切换的那个"松开沿"(如长按 Confirm 开书后松手)
      //   属于旧活动, 不应泄漏给刚进入的新活动, 否则新阅读器会把同一个松开沿当成本次输入而误开功能菜单。
      //   只清 one-shot 边沿, 不动 isPressed 电平态, 长按跨切换不受影响。
      mappedInput.consumeInputEdges();
      // [2026-11-27 响应性修复] 同时清"阻塞期锁存"的按键沿(见 Pop 分支同款注释)。
      mappedInput.clearLatchedEdges();

      lock.unlock();  // onEnter may acquire its own lock
      currentActivity->onEnter();

      // onEnter may request another pending action, we will handle it in the next loop iteration
      continue;
    }
  }

  if (requestedUpdate.exchange(false)) {
    // Using direct notification to signal the render task to update
    // Increment counter so multiple rapid calls won't be lost
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  }
}

void ActivityManager::exitActivity(const RenderLock& lock) {
  // Note: lock must be held by the caller
  if (currentActivity) {
    currentActivity->onExit();
    currentActivity.reset();
  }
}

void ActivityManager::replaceActivity(std::unique_ptr<Activity>&& newActivity) {
  // Note: no lock here, this is usually called by loop() and we may run into deadlock
  if (currentActivity) {
    // Defer launch if we're currently in an activity, to avoid deleting the current activity
    // leading to the "delete this" problem
    pendingActivity = std::move(newActivity);
    pendingAction = PendingAction::Replace;
  } else {
    // No current activity, safe to launch immediately
    currentActivity = std::move(newActivity);
    currentActivity->onEnter();
  }
}

void ActivityManager::goToFileTransfer(bool autoConnectWifi) {
  // autoConnectWifi=true 时(CMD:WEB 触发): 文件传输活动进入后跳过"网络模式选择"界面,
  // 直接读取已存 Wi-Fi 凭据自动连网并起 Web 服务(零触控); 其余调用方(OtherTransfer/SyncApp)保持默认 false。
  replaceActivity(std::make_unique<CrossPointWebServerActivity>(renderer, mappedInput, autoConnectWifi));
}

void ActivityManager::goToPhonePush() { replaceActivity(std::make_unique<PhonePushActivity>(renderer, mappedInput)); }
// [2026-08-22] SyncAppActivity: 首页 6 格"Upgrade App"格与 VR/PhonePush 内部的"Sync/App"行
// 均经此入口跳到二级页(SyncAppActivity 内部再分发到各具体功能 Activity)。
// 与 gotoVRCodeActivity() 同构, 仅置 pending 不立即消费(调用栈内不能消费, 见 290-298 注释)。
void ActivityManager::goToSyncApp() { replaceActivity(std::make_unique<SyncAppActivity>(renderer, mappedInput)); }
void ActivityManager::goToUpdate() { replaceActivity(std::make_unique<SystemUpdateActivity>(renderer, mappedInput)); }
void ActivityManager::goToBookDownloadTest() {
  // 【2026-08-13 重构】CloudBookDownloadActivity 现接收 status==0 的 CloudFileItem 列表(不再接收单个 DownloadTask)。
  //   这里直接构造一个 status==0 的测试项(走单线程 for 循环下载 + 自管记录),不再经 DownloadQueue / DownloadScheduler。
  CloudFileItem item;
  item.id = 3840;                                                 // 记录主键
  item.type_id = 3840;                                            // 决定落盘子目录 /cloud/<type_id>
  item.type = 0;                                                  // 业务类型 FILE_TYPE_BOOK
  item.name = "NewBook";                                          // 文件名
  item.url = "https://www.gutenberg.org/ebooks/45304.txt.utf-8";  // 下载链接
  item.status = 0;                                                // 0=未下载(进入即触发下载)
  std::vector<CloudFileItem> items{std::move(item)};
  replaceActivity(std::make_unique<CloudBookDownloadActivity>(renderer, mappedInput, std::move(items)));
}

void ActivityManager::goToSettings(int focusIndex) {
  replaceActivity(std::make_unique<SettingsActivity>(renderer, mappedInput, focusIndex));
  // 与 goToSleep() 同构: replaceActivity 仅设 pending, 真正的切换 + 重绘要在
  // ActivityManager::loop() 里消费。串口 CMD:SET 在 main.cpp 主循环里触发,
  // 若此时 g_pushOverlayActive 为真, 主循环会跳过 line 1643 的 activityManager.loop(),
  // pending 永不被消费 -> 界面跳不动。这里同步调一次 loop() 直接消费切换, 绕过该闸门。
  loop();
}

// [2026-11-10 传书/扫码退出回设置] 见 ActivityManager.h 同名方法注释。
void ActivityManager::launchOverSettings(std::unique_ptr<Activity>&& top, const int focusIndex) {
  if (currentActivity != nullptr || pendingActivity) {
    // 非预期调用环境(仅 setup() reopen 路由应使用本方法): 退化为 replace 语义保底,
    // 行为等同旧实现(单 Activity 上栈), 不崩溃不泄漏。
    LOG_ERR("ACT", "launchOverSettings called with active activity, fallback to replace");
    pendingActivity = std::move(top);
    pendingAction = PendingAction::Replace;
    return;
  }
  // 栈底垫设置页: 构造时带 focusIndex, onEnter 消费它定位选中项(SettingsActivity.cpp:200)
  // 并写导航记录 —— 与正常进入设置页完全同构。先 onEnter 再入栈, 保证弹栈回来时选中项就绪。
  auto settings = std::make_unique<SettingsActivity>(renderer, mappedInput, focusIndex);
  settings->onEnter();
  stackActivities.push_back(std::move(settings));
  LOG_DBG("ACT", "launchOverSettings: Settings(focus=%d) stacked (size=%zu), launching top",
          focusIndex, stackActivities.size());
  // 栈顶子页为 currentActivity: 与 replaceActivity 空栈路径(ActivityManager.cpp:246-250)同构。
  currentActivity = std::move(top);
  currentActivity->onEnter();
}

std::string ActivityManager::currentActivityName() const {
  // ActivityManager 是 Activity 的 friend,可访问 protected 的 name 成员。
  // 返回当前活动名(如 "Settings"/"Home"/"Reader"),供睡前记录 resumeActivity。
  return currentActivity ? currentActivity->name : "";
}

void ActivityManager::goToFileBrowser(std::string path) {
  replaceActivity(std::make_unique<FileBrowserActivity>(renderer, mappedInput, std::move(path)));
}

void ActivityManager::goToRecentBooksPicker() {
  // 「最近阅读」选择器(首页 "Book" 按钮入口): 列出最近阅读书目, 选中 Confirm 即跳阅读页;
  // 长按 Confirm 可从列表移除该书。2026-10-23 起为「最近阅读」的唯一样式与唯一入口
  // (原 RecentBooksActivity 已并入本类)。
  replaceActivity(std::make_unique<RecentBooksPickerActivity>(renderer, mappedInput));
}

void ActivityManager::goToBrowser() {
  const auto& servers = OPDS_STORE.getServers();
  // Skip the server picker when there's only one server configured
  if (servers.size() == 1) {
    replaceActivity(std::make_unique<OpdsBookBrowserActivity>(renderer, mappedInput, servers[0]));
  } else {
    replaceActivity(std::make_unique<OpdsServerListActivity>(renderer, mappedInput, true));
  }
}

void ActivityManager::goToReader(std::string path, const bool allowFastInitialRefresh, const ReaderOrigin origin,
                                 const bool fromEntryRestart) {
  readerOrigin_ = origin;   // [2026-10-23] 标记来源界面, 供 Back 路由与 onExit 静默重启续进类型(见 ReaderOrigin 枚举)
  // [2026-11-30 EPUB 开书必重启] 每次进书由参数重写"重启回来的重开"标记(无残留),
  //   ReaderActivity 进书堆闸据此跳过 —— 保证"开一次书只重启一次"(见 readerEntryRestarted() 注释)。
  readerEntryRestarted_ = fromEntryRestart;
  replaceActivity(std::make_unique<ReaderActivity>(renderer, mappedInput, std::move(path), allowFastInitialRefresh));
}

// [2026-10-23] 把来源界面映射为 NVS reopen_type(集中一处, 各阅读器不再各写一份三元表达式)。
//   RecentBooks → 8 (回最近阅读选择器, 黑底反白样式)
//   FileBrowser → 7 (回文件浏览器并定位本书目录)
//   None        → 9 (回主页)
uint8_t ActivityManager::readerReopenType() const {
  switch (readerOrigin_) {
    case ReaderOrigin::RecentBooks: return 8;
    case ReaderOrigin::FileBrowser: return 7;
    case ReaderOrigin::None: break;
  }
  return 9;
}

// [2026-09-23 修正] 已移除 pushReader / swapActivity(原"父活动常驻栈"方案): 大书加载时父活动白占堆 → OOM 重启。
//   改由 goToReader(fromFileBrowser) 标记来源 + handleBackNavigation 按需 goToFileBrowser(path) 重建(见 ReaderUtils.h),
//   既满足"SD/文件浏览器打开 → Back → 回文件浏览器目录", 又不占 RAM。

void ActivityManager::goToSleep(bool fromTimeout, bool forPowerOff) {
  replaceActivity(std::make_unique<SleepActivity>(renderer, mappedInput, fromTimeout, forPowerOff));
  loop();  // Important: sleep screen must be rendered immediately, the caller will go to sleep right after this returns
}

void ActivityManager::requestGoToSettings() {
  // 仅置 pending(延迟切换)。参见 ActivityManager.h 中同名方法的注释:
  // 不在此调 loop(),避免从"当前 Activity 的 loop() 调用栈内"(如 WebServer 命令处理器)
  // 触发立即消费而删除仍在栈上的当前 Activity。
  replaceActivity(std::make_unique<SettingsActivity>(renderer, mappedInput));
}

// [2026-08-22] SyncAppActivity 延迟切换变体: 内部仅置 pending(不调 loop(), 不消费),
// 语义与 requestGoToSettings() 一致; 留给串口命令处理器 / 其它非 UI 上下文使用。
void ActivityManager::requestGoToSyncApp() {
  replaceActivity(std::make_unique<SyncAppActivity>(renderer, mappedInput));
}

void ActivityManager::requestGoToSleep() {
  // 仅置 pending(延迟切换),语义同 requestGoToSettings()。手动休眠(fromTimeout=false)。
  replaceActivity(std::make_unique<SleepActivity>(renderer, mappedInput, false));
}

void ActivityManager::goToBoot() { replaceActivity(std::make_unique<BootActivity>(renderer, mappedInput)); }

void ActivityManager::goToBootLock() { replaceActivity(std::make_unique<BootLockActivity>(renderer, mappedInput)); }

void ActivityManager::goToFullScreenMessage(std::string message, EpdFontFamily::Style style) {
  replaceActivity(std::make_unique<FullScreenMessageActivity>(renderer, mappedInput, std::move(message), style));
}

void ActivityManager::gotoVRCodeActivity() {
  // 仅置 pending(延迟切换), 与 requestGoToSettings()/goToSleep() 同构: 真正的切换 + 重绘
  // 由外层 ActivityManager::loop()(main.cpp 每轮均无条件调用) 在 Home::loop 返回后消费。
  // 【禁止在此同步调 loop()】 原因: 当从 Home::loop 内部的按钮回调(activateSelection)触发时,
  // 同步 loop() 会先重入 Home::loop(currentActivity 仍为 Home), 再在 consumePending 里把仍活跃于
  // 调用栈的 Home 对象销毁(reset) → use-after-free / 栈帧损坏 → "Cache error / MMU entry fault"
  // 崩溃(见 2026-08-17 的崩溃: 首屏退回 Home 后按 Confirm 进 VR 即触发)。
  // 原注释担心的 g_pushOverlayActive 跳过 main.cpp 的 activityManager.loop() 机制已不存在
  // (g_pushOverlayActive 仅余注释, main.cpp:894 仍无条件调用 activityManager.loop()), 故删此
  // 同步 loop 既消除重入崩溃, 又不破坏 CMD:VR 的切换(main loop 会正常消费 pending)。
  replaceActivity(std::make_unique<VRCodeActivity>(renderer, mappedInput));
}

void ActivityManager::goHome(HomeMenuItem initialMenuItem) {
  if (initialMenuItem == HomeMenuItem::NONE && currentActivity) {
    const auto& activityName = currentActivity->name;
    if (activityName == "FileBrowser") {
      initialMenuItem = HomeMenuItem::FILE_BROWSER;
    } else if (activityName == "RecentBooksPicker") {
      // [2026-10-23 合并] 原分支是 activityName == "RecentBooks" → HomeMenuItem::RECENTS, 但首页
      //   2026-09-04 精简为 4 格后已无「最近阅读」格(RECENTS 在 menuItemToIndex 里会回落到第 0 格),
      //   属死映射; 且 RecentBooksActivity 已删除, 现唯一入口是 RecentBooksPickerActivity(从 Book 格进),
      //   故回 Home 时光标落在 Book 格(RETURN_TO_READING)最贴近来处。
      initialMenuItem = HomeMenuItem::RETURN_TO_READING;
    } else if (activityName == "OpdsBookBrowser") {
      initialMenuItem = HomeMenuItem::OPDS_BROWSER;
    } else if (activityName == "CrossPointWebServer") {
      initialMenuItem = HomeMenuItem::FILE_TRANSFER;
    } else if (activityName == "Settings") {
      initialMenuItem = HomeMenuItem::SETTINGS_MENU;
    } else if (activityName == "SyncApp") {
      // [2026-08-22] SyncAppActivity 退出(按 Back)回 Home 时, 光标直接落在第 5 格"Sync/App"上,
      //   与 HomeMenuItem::UPGRADE_APP(原第 5 格标签)对齐, 避免回到首页后光标丢失。
      initialMenuItem = HomeMenuItem::UPGRADE_APP;
    }
  }
  replaceActivity(std::make_unique<HomeActivity>(renderer, mappedInput, initialMenuItem));
}
void ActivityManager::goToCrashReport() { replaceActivity(std::make_unique<CrashActivity>(renderer, mappedInput)); }

void ActivityManager::ensureHomeAtStackBottom() {
  // [导航栈恢复兜底 2026-09-22] 见 ActivityManager.h 同名方法注释。
  // 仅在"栈顶非 Home 且栈底无 Home"时合成, 避免重复堆叠或覆盖正常启动路径。
  if (!currentActivity) return;                       // 无当前活动(理论上不会发生), 跳过
  if (currentActivity->isHomeActivity()) return;      // 当前已是 Home, 无需合成
  // 栈底(bottom, 即 stackActivities[0])若已是 Home 则不重复合成。
  const bool bottomIsHome = !stackActivities.empty() && stackActivities.front()->isHomeActivity();
  if (bottomIsHome) return;
  // 构造一个未初始化的 HomeActivity 合成到【整条返回链的最底端】(insert 到 stackActivities[0])。
  // [2026-11-10 修正插入位置] 旧实现 push_back(压在栈顶活动正下方): 当 launchOverSettings 已把
  //   设置页垫在栈底时(reopenType 3/4/5/14/15 路由), Home 会被插在 Settings 与子页【之间】
  //   → 子页 finish() 先弹到合成的 Home 而非设置页("退出传书/扫码不回设置"实测根因)。
  //   改 insert 到开头: 栈序变 [Home, Settings, 子页], 退出链 = 子页→设置→Home, 两全。
  //   对旧调用场景(栈为空)行为不变(空栈 insert(begin) == push_back)。
  //   不调 onEnter: 见头文件注释(避免改写 navPath / 触发 SD IO)。
  stackActivities.insert(stackActivities.begin(), std::make_unique<HomeActivity>(renderer, mappedInput));
  LOG_DBG("ACT", "Recovery: synthesized Home at chain bottom (depth=%zu)", stackActivities.size());
}

void ActivityManager::pushActivity(std::unique_ptr<Activity>&& activity) {
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while pushActivity is not expected");
    pendingActivity.reset();
  }
  pendingActivity = std::move(activity);
  pendingAction = PendingAction::Push;
}

void ActivityManager::popActivity() {
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while popActivity is not expected");
    pendingActivity.reset();
  }
  pendingAction = PendingAction::Pop;
}

// [2026-09-23 修正] 已移除 hasStackedActivity(): 不再用"栈内是否留有父活动"判断返回目标;
//   改用 goToReader(fromFileBrowser) 显式标记来源, 由 handleBackNavigation 直接路由(见 ReaderUtils.h)。

bool ActivityManager::preventAutoSleep() const { return currentActivity && currentActivity->preventAutoSleep(); }

bool ActivityManager::isReaderActivity() const {
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->isReaderActivity(); }) ||
         (currentActivity && currentActivity->isReaderActivity());
}

// 【作用】只问"当前这一屏是不是阅读器正文/开书加载器", 不看 stackActivities。
//         与 isReaderActivity() 的整栈语义互补: 后者用于睡眠恢复来源、倾角/晃动翻页通电
//         (阅读器压栈期间这些场景仍应视为"在阅读中"); 前者专供底部提示条点击合成开关,
//         因为提示条是【按当前画面】绘制的 —— 菜单/书签页画了提示条就应能点。
// 【入参】无。
// 【返回值】true = currentActivity 存在且自身 isReaderActivity() 为 true; 否则 false。
bool ActivityManager::currentActivityIsReaderBody() const {
  return currentActivity && currentActivity->isReaderActivity();
}

// 【作用】见头文件: 提示条点击合成判据改为画面自声明(默认 = isReaderActivity(), 旧行为不变)。
bool ActivityManager::currentActivitySuppressesHintBarTaps() const {
  return currentActivity && currentActivity->suppressesHintBarTaps();
}

bool ActivityManager::handleForcedRefresh() { return currentActivity && currentActivity->handleForcedRefresh(); }

bool ActivityManager::skipLoopDelay() const { return currentActivity && currentActivity->skipLoopDelay(); }

ScreenshotInfo ActivityManager::getScreenshotInfo() const {
  if (currentActivity) {
    return currentActivity->getScreenshotInfo();
  }
  return {};
}

void ActivityManager::requestUpdate(bool immediate) {
  if (immediate) {
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  } else {
    // Deferring the update until current loop is finished
    // This is to avoid multiple updates being requested in the same loop
    requestedUpdate = true;
  }
}
void ActivityManager::requestUpdateAndWait() {
  if (!renderTaskHandle) {
    return;
  }

  // Atomic section to perform checks
  taskENTER_CRITICAL(&activityManagerSpinlock);
  auto currTaskHandler = xTaskGetCurrentTaskHandle();
  auto mutexHolder = xSemaphoreGetMutexHolder(renderingMutex);
  bool isRenderTask = (currTaskHandler == renderTaskHandle);
  bool alreadyWaiting = (waitingTaskHandle != nullptr);
  bool holdingRenderLock = (mutexHolder == currTaskHandler);
  if (!alreadyWaiting && !isRenderTask && !holdingRenderLock) {
    waitingTaskHandle = currTaskHandler;
  }
  taskEXIT_CRITICAL(&activityManagerSpinlock);

  // Render task cannot call requestUpdateAndWait() or it will cause a deadlock
  assert(!isRenderTask && "Render task cannot call requestUpdateAndWait()");

  // There should never be the case where 2 tasks are waiting for a render at the same time
  assert(!alreadyWaiting && "Already waiting for a render to complete");

  // Cannot call while holding RenderLock or it will cause a deadlock
  assert(!holdingRenderLock && "Cannot call requestUpdateAndWait() while holding RenderLock");

  xTaskNotify(renderTaskHandle, 1, eIncrement);
  // [2026-09-18 TWDT 修复] 原 ulTaskNotifyTake(pdTRUE, portMAX_DELAY) 会无限阻塞 loopTask, 直到 render 任务画完首帧。
  //   若首帧渲染耗时 >5s(大书/深恢复页同步建索引、SD 字体预热等都在 render 任务里跑、且持 renderingMutex),
  //   loopTask 被卡在此处、无法返回 loop() 顶层喂 TWDT → 5s 后 TWDT panic(日志点名 loopTask, 实则是 render 在干活)。
  //   改为带超时轮询: 每 1s 唤醒一次, 若渲染未完成则 resetTaskWatchdogIfSubscribed() 喂狗(loopTask 已订阅 TWDT, 此调用生效),
  //   渲染完成通知到达即退出。这样无论首帧多长, loopTask 都不会被看门狗误杀。
  //   作用: resetTaskWatchdogIfSubscribed() —— 仅当前任务(loopTask)已订阅 TWDT 才 esp_task_wdt_reset(), 未订阅时静默 no-op。
  while (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000)) == 0) {
    resetTaskWatchdogIfSubscribed();  // 阻塞等待期间持续喂 loopTask 看门狗, 防长渲染触发 TWDT
  }
}

// RenderLock

RenderLock::RenderLock() {
  // [2026-10-16 TWDT 修复] 原 xSemaphoreTake(renderingMutex, portMAX_DELAY) 会【无限阻塞】等待渲染互斥量。
  //   触发场景(选章节闪退): 选章节时 EpubReaderActivity 的 resultHandler 内 `RenderLock lock(*this)`(EpubReaderActivity.cpp:916)
  //   把 section.reset(), 令下一轮 render 任务持锁同步重建大章节(build 可 >5s, 见 EpubReaderActivity.cpp:1221-1369 的
  //   startBuild/buildSomeMore 同步布局)。此间 loopTask 在以下任一处 `RenderLock lock;` 取锁会被卡 >5s:
  //     · ActivityManager::loop() 的 Pop 分支(:131) 与 Push/Replace 分支(:186)
  //     · 各 Activity 的 resultHandler 内 RenderLock lock(*this)(如 EpubReaderActivity.cpp:916)
  //   而 loopTask 已被 main.cpp:1444 enableLoopWDT() 订阅 TWDT, 且仅在其【顶层 loop() 返回时】才喂狗 —— 卡在取锁处
  //   loop() 永不返回 → 看门狗饿死 → 5s 后 TWDT panic(日志点名 loopTask) → 重启。
  //   注意: render 任务本身【未订阅】TWDT, 故持锁长 build 不会令它自己死, 只连累等待方 loopTask。
  //   改为带超时轮询: 每 500ms 唤醒一次, 未取到锁则 resetTaskWatchdogIfSubscribed() 喂狗(loopTask 已订阅才生效,
  //   render 任务未订阅故为 no-op), 取到锁即继续。效果与 requestUpdateAndWait() 的 2026-09-18 修复完全同构:
  //   无论渲染/构建耗时多长, 等待方都不会被看门狗误杀。
  //   入参: 无(取全局 activityManager.renderingMutex)。
  //   作用: resetTaskWatchdogIfSubscribed() —— 仅当前任务已订阅 TWDT 才 esp_task_wdt_reset(), 未订阅静默 no-op。
  while (xSemaphoreTake(activityManager.renderingMutex, pdMS_TO_TICKS(500)) == pdFALSE) {
    resetTaskWatchdogIfSubscribed();  // 等待渲染互斥量期间持续喂当前任务看门狗, 防长渲染/长构建触发 TWDT
  }
  isLocked = true;
}

RenderLock::RenderLock([[maybe_unused]] Activity&) {
  // 与无参重载同构: 等待渲染互斥量期间轮询喂狗, 防长渲染饿死订阅了 TWDT 的等待方(如 loopTask)。
  while (xSemaphoreTake(activityManager.renderingMutex, pdMS_TO_TICKS(500)) == pdFALSE) {
    resetTaskWatchdogIfSubscribed();
  }
  isLocked = true;
}

RenderLock::~RenderLock() {
  if (isLocked) {
    xSemaphoreGive(activityManager.renderingMutex);
    isLocked = false;
  }
}

void RenderLock::unlock() {
  if (isLocked) {
    xSemaphoreGive(activityManager.renderingMutex);
    isLocked = false;
  }
}

/**
 *
 * Checks if renderingMutex is busy.
 *
 * @return true if renderingMutex is busy, otherwise false.
 *
 */
bool RenderLock::peek() { return xQueuePeek(activityManager.renderingMutex, NULL, 0) != pdTRUE; };
