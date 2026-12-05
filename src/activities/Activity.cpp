#include "Activity.h"

#include <Arduino.h>     // delay()：弹窗停留用
#include <HalStorage.h>  // Storage 单例：ready() 判断挂载状态、begin() 重新挂载
#include <I18n.h>        // tr(STR_INSERT_SD)：取当前语言的"请插入SD卡"文案

// 四个"SD 文件后端"store 的单例宏：补挂 SD 成功后补读开机时因卡未就绪而漏掉的那批 loadFromFile()。
// 它们都是 PersistableStore 派生类且 kPersistToNvs=false → 数据落在 SD 的 /.aireader/ 下。
// 注: 四个头都按 main.cpp 的写法用双引号 —— 它们分别在 src/ 与 lib/KOReaderSync/ 下,
//     PlatformIO 已把这两个目录加进 -I 搜索路径, 从 src/activities/ 下也能直接找到。
#include "CrossPointState.h"          // #define APP_STATE       CrossPointState::getInstance()
#include "RecentBooksStore.h"         // #define RECENT_BOOKS    RecentBooksStore::getInstance()
#include "KOReaderCredentialStore.h"  // #define KOREADER_STORE  KOReaderCredentialStore::getInstance()
#include "OpdsServerStore.h"          // #define OPDS_STORE      OpdsServerStore::getInstance()

#include "ActivityManager.h"
#include "components/UITheme.h"  // GUI 宏 -> 当前主题，提供 drawPopup()

namespace {
// "请插入SD卡"弹窗在屏幕上的停留时长(ms)。墨水屏刷新本身就慢，1.2s 能保证用户看清，
// 又不至于让人觉得机器卡住。与 BmpViewerActivity 里 delay(1000) 的既有惯例保持同量级。
constexpr uint32_t SD_POPUP_DWELL_MS = 1200;
}  // namespace

void Activity::onEnter() { LOG_DBG("ACT", "Entering activity: %s", name.c_str()); }

void Activity::onExit() { LOG_DBG("ACT", "Exiting activity: %s", name.c_str()); }

void Activity::loop() { }

void Activity::requestUpdate(bool immediate) { activityManager.requestUpdate(immediate); }

void Activity::requestUpdateAndWait() { activityManager.requestUpdateAndWait(); }

void Activity::onGoHome(HomeMenuItem item) { activityManager.goHome(item); }

void Activity::onSelectBook(const std::string& path, const ReaderOrigin origin) {
  activityManager.goToReader(path, /*allowFastInitialRefresh=*/false, origin);
}

void Activity::startActivityForResult(std::unique_ptr<Activity>&& activity, ActivityResultHandler resultHandler) {
  this->resultHandler = std::move(resultHandler);
  activityManager.pushActivity(std::move(activity));
}

void Activity::setResult(ActivityResult&& result) { this->result = std::move(result); }

void Activity::finish() { activityManager.popActivity(); }

Activity::ListTouchResult Activity::handleListTouch(int& selectedIndex, const int itemCount, const int listTop,
                                                    const int listHeight, const bool hasSubtitle,
                                                    const int rowStepOverride) {
  // [2026-11-14 e39p1_touch] 作用: 取当前主题的每页行数, 再由本 Activity 的列表视口
  //   算出"当前显示页首项", 传给 MappedInputManager 做触摸行号换算 —— 必须与
  //   GUI.drawList(..., pageStartOverride) 用的是同一个值, 否则滑动翻页后点第 N 行
  //   会命中"选中项所在页"的第 N 项(与屏幕上看到的项不一致)。
  // [2026-11-14 二次修复] rowStepOverride > 0 时改用调用方的真实行距(如 SD 浏览器
  //   drawList 传 rowHeightOverride=60), 否则主题默认 40 —— 旧实现固定 40, 点第 5 行
  //   会按 40px 步长算成第 7 行。绘制/命中/分页三处必须同一口径。
  int pageItems = GUI.getListPageItems(listHeight, hasSubtitle);
  if (rowStepOverride > 0) {
    pageItems = listHeight / rowStepOverride;
    if (pageItems < 1) pageItems = 1;
  }
  // 作用: listPageStart() —— 取当前显示页首项; 视口失配时永久清除(防环绕复活旧视口)。
  const int pageStartOverride = listPageStart(selectedIndex, pageItems);
  int touched = -1;
  if (mappedInput.wasListItemTouchedDown(touched, itemCount, selectedIndex, listTop, listHeight, hasSubtitle,
                                         pageStartOverride, rowStepOverride)) {
    if (selectedIndex != touched) {
      selectedIndex = touched;
      requestUpdate();
    }
    return ListTouchResult::Consumed;
  }
  if (mappedInput.wasListItemTapped(touched, itemCount, selectedIndex, listTop, listHeight, hasSubtitle,
                                    pageStartOverride, rowStepOverride)) {
    selectedIndex = touched;
    // [2026-11-14] 选中项被 tap 改动 -> 视口 anchor 失配, listViewportValid() 会永久清除,
    //   下一帧 listPageStart() 跟随新的 selectedIndex(它就在刚点的这一页), 无需手动清标记。
    return ListTouchResult::Activated;
  }
  return ListTouchResult::None;
}

// ---------------------------------------------------------------------------
// Activity::reloadSdBackedStores
//
// 【作用】补读所有走"SD 文件后端"的持久化 store。声明见 Activity.h 的同名注释。
//         调用时机只有两处，都是"卡刚刚挂上"的时刻：
//           ① Activity::requireSdCard() 里按需挂载成功后；
//           ② HomeActivity::loop() 的后台轮询挂载成功后。
//         这两处都保证此刻 Storage.ready()==true，读的是真实磁盘内容。
// 【入参】无。
// 【返回值】无。
// ---------------------------------------------------------------------------
void Activity::reloadSdBackedStores() {
  // 作用: 各 store 的 loadFromFile() -> bool。内部先 Storage.exists(path) 判文件在不在，
  //       不存在(首次开机/没这本书)就静默返回 false，保留内存里的默认值，不打错误日志。
  //       四者的 getFilePath() 分别指向 /.aireader/ 下的 state.json / recent.json 等。
  APP_STATE.loadFromFile();      // 应用运行状态(上次打开的书、导航路径…)
  RECENT_BOOKS.loadFromFile();   // 最近阅读列表 —— 首页"继续阅读"的数据源
  KOREADER_STORE.loadFromFile(); // KOReader 同步凭据
  OPDS_STORE.loadFromFile();     // OPDS 服务器列表
  LOG_INF("SD", "Reloaded SD-backed stores after on-demand mount (by %s)", name.c_str());
}

// ---------------------------------------------------------------------------
// Activity::requireSdCard
//
// 【作用】需要 SD 卡的动作的统一前置守卫。三段式：已就绪→放行；未就绪→补挂一次；
//         补挂仍失败→画"请插入SD卡"弹窗、停留 1.2s、请求重绘回原界面，返回 false。
// 【入参】无。
// 【返回值】true = 可以继续；false = 调用方必须立刻 return，不要进入需要 SD 的界面。
// ---------------------------------------------------------------------------
bool Activity::requireSdCard() {
  // ① 常规路径：开机已挂上卡，直接放行，零开销。
  //    作用: HalStorage::ready() const -> bool，转发到 SDCardManager::ready()，
  //          读的是 begin() 时置的 initialized 标志，不碰硬件。
  if (Storage.ready()) return true;

  // ② 热插拔补救：卡可能是开机之后才插进去的。SDCardManager::begin() 可重复调用
  //    （SDMMC 路径复用已有的块设备对象，重跑一遍上电时序 + 卷挂载），失败也只是
  //    再打一条 [SD] 日志，不会破坏已有状态，所以这里试一次是安全的。
  //    作用: HalStorage::begin() -> bool，1 = 挂载成功，0 = 仍然没卡/卡坏。
  //    [PSRAM 实验 2026-08-31] E39P1_NO_SD 下跳过重试: GPIO33-37 已被 OPI PSRAM 独占,
  //    SDMMC 重初始化只会往死总线上打命令(0x107 超时 ×4, 白白卡顿数百 ms), 直接走③弹提示。
#ifndef E39P1_NO_SD
  if (Storage.begin()) {
    LOG_INF("SD", "Card mounted on demand by %s", name.c_str());
    // 补挂成功 → 补读开机时因为 SD 未就绪而空转的那两次 loadFromFile()。
    //    为什么必须补: main.cpp 的 setup() 只在 Storage.ready() 为真时才读一次
    //    (APP_STATE / RECENT_BOOKS)。开机那一刻卡没就绪 → 那次读被跳过 → 内存里
    //    两份数据都是空/默认值。若不在这里补读, 用户进了文件浏览器能看到书,
    //    但首页"继续阅读"和"上次读到哪"仍然是一片空白, 直到下次重启才会带上 ——
    //    表现为"插着卡却像没读过书", 很难排查。
    reloadSdBackedStores();
    return true;
  }
#endif

  // ③ 确认无卡：提示用户，并停在当前界面（不跳转到需要 SD 的 Activity）。
  LOG_ERR("SD", "Action blocked in %s: no SD card", name.c_str());
  //    作用: BaseTheme::drawPopup(renderer, msg) -> Rect，居中画一个黑底白字的提示框
  //          并且内部已经调用 displayBuffer() 把这一帧推到墨水屏，无需调用方再刷。
  GUI.drawPopup(renderer, tr(STR_INSERT_SD));
  delay(SD_POPUP_DWELL_MS);  // 让提示在墨水屏上停留够久，用户能看清
  //    作用: 请求重绘当前 Activity，把弹窗覆盖掉、恢复原界面（如 Home 菜单）。
  requestUpdate();
  return false;
}
