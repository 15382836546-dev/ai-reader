#ifdef E39P1_PREVIEW_HOME
// [2026-11-17 e39p1_preview] 预览环境首页实现在 HomePreviewActivity.cpp, 本 TU 故意空编译;
// 其它 env 不受影响, 仍然编下面这份原版 HomeActivity。
#else

#include "HomeActivity.h"

#include <Arduino.h>  // millis()：SD 后台轮询的间隔计时(2026-10-08)
#include <SdCardFontSystem.h>  // 全局 sdFontSystem：重新发现/加载 SD 卡上的自定义字体(2026-10-09)
#include <Bitmap.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Utf8.h>
#include <Xtc.h>
#include <freertos/FreeRTOS.h>  // [2026-11-25 封面后台任务] xTaskCreatePinnedToCore
#include <freertos/task.h>      // vTaskDelete / 任务优先级常量

#include <cstring>
#include <memory>  // [2026-11-25 封面后台任务] std::unique_ptr 管理 worker 的路径参数生命周期
#include <vector>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "RecentBooksStore.h"
#include "activities/util/EmptyActivity.h"  // [2026-11-11 云端入口跳板] PhonePush 改"打开即静默重启", 经 EmptyActivity 过渡
#include "components/UITheme.h"
#include "fontIds.h"
#include "uiTypography.h"  // [2026-11-26] kUiOnlyPointSize: 界面唯一字号档
#include "Logging.h"
#include "NvsStore.h"  // NvsStore::instance()：首页选中功能按钮下标跨重启/断电持久化(2026-10-14 修复)
#include "SilentRestart.h"  // [2026-09-20] 导航记录: recordNavigation() / kNav* 常量

// 静态成员定义(声明在 HomeActivity.h)。初值 0 = 首次开机进首页时选中第一项。
int HomeActivity::lastSelectorIndex = 0;

// 静态成员定义(声明在 HomeActivity.h)。false = 本开机周期内还没放弃过 SD 后台轮询。
bool HomeActivity::sdPollGaveUp = false;

// [2026-10-16] 非 Silent 启动(关机再开机/深睡唤醒)时由 main.cpp setup() 调用, 把首页选中项清回 Book(0)。
// 【作用】清两级"首页选中记忆": ① 静态 lastSelectorIndex(本开机周期内回退) 归 0;
//         ② NVS "homesel" 键写 0(NvsStore::setHomeSelectedIndex)。
// 【为什么】选中项自 2026-10-14 起持久化到 NVS, 本意是静默重启(同次开机周期)后恢复原项(如 Cloud);
//         但 NVS 掉电不丢 → 冷启动也恢复"上次点过的项"(如 Settings), 用户要求开机默认 Book。
//         只在非 Silent 启动调用, Silent 重启恢复能力保留。
// 【入参】无。【返回值】无。幂等, 重复调用无副作用; NVS 未初始化时 setHomeSelectedIndex 静默跳过。
void HomeActivity::resetPersistedSelection() {
  lastSelectorIndex = 0;                              // ① 本开机周期回退值归 0(Book)
  NvsStore::instance().setHomeSelectedIndex(0);       // ② 作用: 把 0 写入 NVS("homesel"), 下次 onEnter 恢复成 Book
}

namespace {
// 【2026-10-08 用户指令】首页后台轮询重挂 SD 的两个参数
constexpr unsigned long kSdPollIntervalMs = 500;  // 两次尝试之间的间隔(ms)
constexpr int kSdPollMaxAttempts = 5;             // 最多尝试次数(用户拍板: 5 次)

// [2026-11-25 用户指令] 封面卡片(封面+标题+进度)与状态栏分隔线太近: 在原间距基础上整体
//   再下移 30px。只移卡片不动菜单区(分隔线/工具栏定位不变) —— 卡片与菜单间距 60→30 仍充足,
//   菜单高度不受影响。渲染(render)与触摸命中(loop)两处必须使用同一常量。
constexpr int kHomeCoverTileTopGap = 30;

}  // namespace

int HomeActivity::getMenuItemCount() const {
  // [2026-08-19] 最近书籍卡片改为「不可选中」, 选择循环只含底部固定功能按钮
  // (封面卡片本身仍可作为整体点击打开, 见 loop() 中的 wasTapInRect 处理)。
  // [2026-08-29] 恢复 6: 2x2 精简方案已回退, 6 个功能项全部回到首页(3 列 x 2 行)。
  // [2026-09-04 临时改动] 6 -> 4: 工具栏临时改回 2 列 x 2 行, 只保留
  //   Book / Folders / Settings / Cloud(Scan QR 与 Sync-App 隐藏)。
  //   恢复 6 项时要同步改回: 本函数返回值、render() 里的 menuItems/menuIcons 两个数组、
  //   LyraTheme.h 的 homeMenuGridColumns、LyraTheme.cpp 的 kHomeCellIconScale。
  return 4;
}

void HomeActivity::loadRecentBooks(int maxBooks) {
  recentBooks.clear();
  const auto& books = RECENT_BOOKS.getBooks();
  recentBooks.reserve(std::min(static_cast<int>(books.size()), maxBooks));

  for (const RecentBook& book : books) {
    // Limit to maximum number of recent books
    if (recentBooks.size() >= maxBooks) {
      break;
    }

    // Skip if file no longer exists
    if (RecentBooksStore::isMissing(book)) {
      continue;
    }

    recentBooks.push_back(book);
    // [2026-11-25 撤回] 首页真实封面功能整体移除(用户指令"撤干净, 只保留 Logo 占位",
    //   后台 worker + 缩略图生成已删, 历史实现见 git 提交 e6a334d): 恢复清空内存副本的
    //   coverBmpPath, 让各主题 drawRecentBookCover 走"空 cover"分支绘制默认占位图
    //   (Logo100 / 边框+书签)。仅清内存副本, 不影响 RecentBooksStore 持久化的原始封面路径。
    recentBooks.back().coverBmpPath.clear();
  }
}

// ---------------------------------------------------------------------------
// HomeActivity::pollSdCardInBackground
//
// 【作用】开机时 SD 没挂上的补救措施: 在首页主循环里以固定间隔重试挂载, 成功后
//         补读 SD 后端的持久化数据并刷新首页"继续阅读"。
//         之所以放在首页 loop() 而不是开机流程里: 开机阻塞重试会让"按下电源键到
//         看见首页"变得很长; 放到首页则是"首页已经画出来了, 后台悄悄把卡挂上"。
// 【入参】maxBooks —— 传给 loadRecentBooks() 的首页最多展示书目数。
// 【返回值】无。副作用: 成功时更新 recentBooks / hasOpdsServers 并 requestUpdate()。
//
// 【节流规则】(三条任一不满足就直接返回, 不做任何硬件操作)
//   ① Storage.ready() 已为真 → 卡早就挂上了, 不用忙;
//   ② sdPollGaveUp 已置位   → 本开机周期已放弃;
//   ③ 距上次尝试不足 500ms  → 未到点(第一次例外, 由 onEnter 的 sdPollLastMs 决定 500ms 后开跑)。
//
// 【代价提示】每次失败尝试约 3s(卡没应答时 ACMD41 的命令超时/重试循环, 属 IDF 固有耗时),
//   所以最坏情况(真没插卡)会让首页卡顿 5×3s ≈ 15s 才停止; 插着卡时通常第 1~2 次
//   就成功(实测约 50ms), 几乎无感。若嫌卡顿, 调小 kSdPollMaxAttempts 即可。
// ---------------------------------------------------------------------------
void HomeActivity::pollSdCardInBackground(int maxBooks) {
#ifdef E39P1_NO_SD
  // 【PSRAM 实验配置】GPIO33-37 已被 OPI PSRAM 独占, SDMMC 总线是死的。
  //   main.cpp 在这个宏下连 setup() 里的 Storage.begin() 都跳过了, 这里更不该去碰:
  //   每次尝试只会往死总线上打命令(0x107 超时 ×N), 白白卡住首页。与
  //   Activity::requireSdCard() 里 #ifndef E39P1_NO_SD 的守卫是同一条口径。
  (void)maxBooks;
  return;
#else
  if (Storage.ready()) {
    // [2026-11-11 用户指令] SD 已挂载也不裸短路 —— 兜底检查字库是否已扫描注册:
    //   静默启动的功能(云端/传书/扫码/更新页/Wi-Fi)退出回 Home 时, HomeActivity 是新实例,
    //   字库是否加载取决于进入路径(云端/更新页/Wi-Fi 走 ensureSdReadyForReopen 会 begin;
    //   [2026-11-13] Wi-Fi 因中文 SSID 需 SD CJK 字体已补该守卫, 见 main.cpp reopenType==18。
    //   传书/扫码仍不碰 SD、没人 begin; CMD:* 串口直进功能页同理)。这里统一兜底: 未发现就补
    //   begin(discover + 加载选中字族 + CJK fallback), 已发现则零开销直接过。
    //   [2026-11-11 修正] 历史记录(recentBooks/OPDS)由 onEnter 的 loadRecentBooks 覆盖,
    //   且 onEnter 带"SD ready 但列表空 → reloadSdBackedStores"兜底(本 boot 静默重启
    //   直进功能页、store 从未加载的场景), 本分支无需再管 store, 只补字体。
    //   SD 未挂载的补挂走下方轮询(成功分支自带 reloadSdBackedStores)。
    if (!sdFontSystem.fontsDiscovered()) {
      LOG_INF("HOME", "SD mounted but fonts not discovered yet, catch-up begin()");
      // [2026-11-26 竞态修复] begin+converge 期间会 unloadAll/delete 字体对象, 若渲染任务
      //   并发画首页(书名 CJK miss 钩子→全量 ensureLoaded)会与装载互咬: 实测 300ms 内
      //   卸/装四五轮、Font ID collision、堆碎片化(largest 59.9→30.9KB)。必须持 RenderLock
      //   与渲染任务串行(onEnter 首帧前置路径同款写法)。
      {
        RenderLock lock(*this);
        // [2026-11-26 阅读字号按需装卸] begin() 内部只装 14pt 单实例(home 不显示正文,
        //   读字号实例与 16pt 实例都不装)。持锁: 装载期间会 delete/create 字体对象,
        //   与渲染任务的 CJK miss 钩子(全量 ensureLoaded)并发会互咬(真机事故:
        //   反复卸装 + Font ID collision + 堆碎片 largest 59.9→30.9KB)。
        sdFontSystem.begin(renderer);
      }
      requestUpdate();  // CJK 文本(书名等)此时才换用 SD 字体渲染, 需重绘首页
    } else if (sdFontSystem.needsHomeReload()) {
      // [2026-11-25 回首页回装 / 2026-11-26 简化] 触发条件 = needsHomeReload(): 零实例
      //   (退出阅读器 unloadForIdle 全卸载后)。补装走 beginUiOnly(界面唯一字号档):
      //   只装一个实例, 读字号实例与其它字号实例都不装(home 不显示正文) → 无"先装再卸"的碎片风险。
      //   [2026-11-26 竞态修复] 必须持 RenderLock: 装载会 delete/create 字体对象, 不持锁
      //   会和渲染任务的 CJK miss 钩子(全量 ensureLoaded)互咬 —— 真机事故: 反复装卸
      //   + Font ID collision + 堆碎片(largest 59.9→30.9KB)。
      LOG_INF("HOME", "Home font reload: UI-only %u pt single instance", kUiOnlyPointSize);
      {
        RenderLock lock(*this);
        // [2026-11-26] 单实例(≈6-8KB): 读字号实例都不装 —— home 不显示正文。
        //   进书时阅读器 ensureLoaded() 按生效字号全量升级。
        sdFontSystem.beginUiOnly(renderer, kUiOnlyPointSize);
      }
      requestUpdate();  // 回装/收敛后 CJK UI 文案换用 SD 字体渲染, 需重绘首页
    }
    return;
  }
  if (sdPollGaveUp) return;      // ② 本周期已放弃
  const unsigned long now = millis();
  // ③ 未到点则跳过。用减法判间隔, 天然规避 millis() 的 49 天回绕。
  if (sdPollAttempts > 0 && now - sdPollLastMs < kSdPollIntervalMs) return;
  if (sdPollAttempts >= kSdPollMaxAttempts) {  // 次数用尽 → 进程级放弃
    sdPollGaveUp = true;
    LOG_INF("HOME", "SD poll gave up after %d attempts; card seems absent", kSdPollMaxAttempts);
    // [2026-11-12 修复·无卡唤醒冻屏] 首帧 render 曾在 HomeActivity.cpp:508 骨架帧抑制闸门
    //   (!Storage.ready() && !sdPollGaveUp) 被 return 吃掉(不推屏, 屏上仍是 Boot splash)。
    //   此刻闸门条件刚翻转(置位 sdPollGaveUp), 但本分支原来直接 return —— 没有任何事件源
    //   再发起渲染(无卡+唤醒 Splash 启动+不按键时: 无按键帧、无电池图标变化帧), 被抑制的
    //   首帧永远没机会重推 → "一直卡在 boot 界面"(实机 log 实证: 4689ms give-up 后 55s
    //   无任何 [GFX] 行)。这里补一次 requestUpdate(), 让闸门放行后的下一帧把首页推上去。
    //   副作用: 仅无卡场景多推一帧(推的正是设计想要的"无卡兜底"完整首页); 插卡场景
    //   走上方挂载成功分支(本就带 requestUpdate), 本分支不可达。
    requestUpdate();
    return;
  }
  sdPollLastMs = now;
  sdPollAttempts++;

  // 作用: HalStorage::begin() -> bool。走 SDCardManager::begin() 完整重挂一遍
  //       (SDMMC: 五线主动拉高 500ms → host/slot/card init → sector0 校验读)。
  //       单次 begin() 内部只试 1 轮(见 SdmmcBlockDevice.cpp 的 kMaxAttempts),
  //       多轮重试由本函数承担。
  if (!Storage.begin()) {
    LOG_INF("HOME", "SD poll %d/%d: still not ready", sdPollAttempts, kSdPollMaxAttempts);
    return;
  }

  LOG_INF("HOME", "SD poll %d/%d: mounted, reloading SD-backed stores", sdPollAttempts, kSdPollMaxAttempts);
  // 作用: Activity::reloadSdBackedStores()(Activity.cpp) —— 把 setup() 因卡未就绪
  //       而跳过的那批 loadFromFile() 补回来(APP_STATE / RECENT_BOOKS / KOREADER / OPDS)。
  reloadSdBackedStores();
  hasOpdsServers = OPDS_STORE.hasServers();
  loadRecentBooks(maxBooks);  // 作用: 用刚读回来的书目重建首页卡片列表

  // 作用: 重新发现并加载 SD 卡上的自定义字体。setup 阶段那次 sdFontSystem.begin()(main.cpp)
  //       发生在 SD 还没挂上的时候 —— [2026-10-09] begin() 内部已加 Storage.ready() 闸门, 那次会
  //       跳过扫描并打 "SD not mounted — skip font discovery"(不再有两条误导的 "Fonts directory
  //       not found"), 所以当时只能回退内置字体。现在卡已挂上, 必须再 begin 一次 → 内部
  //       registry_.discover() 会扫 /.fonts 与 /fonts 两个根, 把 SD 字体注册进 renderer 并
  //       setupUiFallbacks(), 这样首页"继续阅读"
  //       的图书名等 CJK 文本才会用 SD 字体渲染(否则一直用内置字体, 书名是豆腐块)。
  //       注意: 不能用 ensureLoaded()(它只在 registryDirty_ 时才重扫), 这里要无条件重扫, 故用 begin()。
  sdFontSystem.begin(renderer);

  requestUpdate();            // 作用: 请求重绘, 让"继续阅读"与 SD 字体立刻显示出来
#endif  // !E39P1_NO_SD
}

void HomeActivity::onEnter() {
  Activity::onEnter();

  // [2026-10-08] 重置后台轮询计数。sdPollLastMs 取当前时刻 → 第一次尝试发生在
  //   进首页 500ms 之后(kSdPollIntervalMs), 而不是 onEnter 当帧(那会和 setup() 里
  //   刚刚失败的那次挂载几乎重叠, 白等 3s)。sdPollGaveUp 是 static, 这里不动它。
  sdPollAttempts = 0;
  sdPollLastMs = millis();
  if (sdPollGaveUp) {
    LOG_INF("HOME", "SD poll already gave up this boot cycle; skip (on-demand mount still available)");
  }

  hasOpdsServers = OPDS_STORE.hasServers();

  // [2026-11-11 修复] 静默重启直进传书/扫码等功能页的 boot: reopenType 3/4/5 分支
  //   (main.cpp BootResume::Silent 路由)不调 ensureSdReadyForReopen(), 若 SD 在 boot 时
  //   未就绪(setup() 的 loadFromFile 被跳过), RECENT_BOOKS/OPDS 等 SD 后端 store 从未被
  //   读入内存; 之后 SD 被别人挂上(如传书页写文件 requireSdCard)时该路径也未必补读。
  //   退出回 Home 时本函数读到的就是空列表 → 首页显示"无打开的书"占位(用户实测 log)。
  //   这里兜底: SD 已就绪但内存列表为空时补读一次(boot 级一次, static 挡重复),
  //   让首帧就带上书目, 而不是等轮询(轮询的"已挂载"分支只补字体不补 store)。
  //   误判代价: 用户真没书时多发一次 JSON 读取(几 KB, 每开机仅一次), 无副作用。
  static bool sdStoresCatchupDone = false;
  if (!sdStoresCatchupDone && Storage.ready() && RECENT_BOOKS.getBooks().empty()) {
    LOG_INF("HOME", "Recent list empty with SD ready; reloading SD-backed stores");
    // 作用: Activity::reloadSdBackedStores() —— APP_STATE / RECENT_BOOKS / KOREADER /
    //       OPDS 四件套 loadFromFile() 补读(各 store 内部 Storage.exists 守卫, 缺文件静默跳过)。
    reloadSdBackedStores();
    sdStoresCatchupDone = true;
  }

  const auto& metrics = UITheme::getInstance().getMetrics();
  loadRecentBooks(metrics.homeRecentBooksCount);

  // [2026-08-19] 最近书籍不再参与选择循环, base 恒为 0: 选择下标直接对应底部 6 个功能按钮。
  const int base = 0;
  if (initialMenuItem != HomeMenuItem::NONE) {
    // 调用方明确点名了要落在哪个功能按钮上 —— 例如 ActivityManager::goHome() 会按离开时的
    // Activity 名字反推(FileBrowser -> FILE_BROWSER、Settings -> SETTINGS_MENU 等)。以它为准。
    // base 是封面区占用的下标数量, 所以功能按钮的真实下标 = base + 该按钮在 6 宫格里的序号。
    selectorIndex = base + menuItemToIndex(initialMenuItem, hasOpdsServers);
  } else {
    // 没有点名(goHome 的名字表里查不到, 比如从 VRCodeActivity 返回, 或静默重启后回主页)时:
    // 恢复上次离开首页时停留的位置, 而不是无条件回到 0。优先读 NVS 持久化值(跨静默重启/断电都保留,
    // 与 Show Button Labels 同策略), 无记录时回退到本开机周期的静态 lastSelectorIndex。
    // 这一行 + NVS 就是"跳到别的页面/重启回来, 选择框保持原位(含 Cloud)"的实现。
    const int persisted = NvsStore::instance().getHomeSelectedIndex();
    selectorIndex = (persisted >= 0) ? persisted : lastSelectorIndex;
  }
  // Clamp selectorIndex in case recentBooks changed while activity was away
  // (恢复的旧下标也走这里兜底: 期间历史书籍可能变少, 旧下标会越界)
  const int totalCount = getMenuItemCount();
  if (selectorIndex >= totalCount) selectorIndex = totalCount - 1;
  if (selectorIndex < 0) selectorIndex = 0;
  lastSelectorIndex = selectorIndex;
  // [2026-10-14] 把当前选中项下标落盘 NVS: 静默重启/断电后回主页仍能选中同一项(如 Cloud)。
  //   放在钳制之后, 保证写入值一定在 [0, totalCount-1] 合法范围内。
  NvsStore::instance().setHomeSelectedIndex(selectorIndex);

  // [导航记录 2026-09-20] 进入即记录当前界面路径 + 选中功能按钮索引, 供静默重启后恢复。
  //   记录"home"使后续从主页发起的静默重启能正确回到主页(而非误判为早前停留的电脑传书等界面)。
  recordNavigation(kNavHome, selectorIndex);

  // [2026-11-25 回首页回装·首帧前置 / 2026-11-26 收敛升级] 触发条件见 needsHomeReload()
  //   (零实例 或 阅读字号主实例仍驻留)。退出阅读器 unloadForIdle 全卸载 SD 字体后, 若不在
  //   首帧渲染前补装, 第一帧会用 flash 内置字渲染并推屏(墨水屏全刷 ~890ms); 英文书回首页
  //   时屏上无 CJK 动态串(书名纯拉丁) → CJK miss 钩子不触发 → 内置字画面停留 ~800ms
  //   (实机实证), 直到 loop 轮询补装后第二帧才换回 SD 字体。中文书无此现象(书名在渲染
  //   半路触发钩子, 首帧即 SD 字体)。这里在 onEnter 返回(ActivityManager 排首帧渲染)
  //   之前同步补装, 首帧即新字体, 错字体中间帧消失, 且省掉"全刷+差刷"两帧中的一帧。
  //   [2026-11-26 阅读字号按需装卸] 补装走 beginUiOnly(界面唯一字号档): 只装【单实例】
  //   (≈6-8KB), 读字号实例都不装 —— Home 不显示正文; 进书时阅读器 onEnter 的
  //   ensureLoaded() 按生效字号全量升级(≈150ms SD 读, 无感)。
  //   未配置字族时 needsHomeReload() 恒 false, 零开销; 已收敛时内部早退, 每轮零成本。
  //   【持锁】beginUiOnly 会 delete/创建字体对象, 必须持 RenderLock(与
  //   WifiSelectionActivity::onEnter 同款写法); ~150-200ms SD 读与开机 begin() 同量级;
  //   【SD 守卫】卡不在位时直接跳过(避免 loadFamily 失败误清字族设置), 交给轮询挂载后兜底。
  if (Storage.ready() && sdFontSystem.needsHomeReload()) {
    LOG_INF("HOME", "Home font reload (pre-render): UI-only %u pt single instance", kUiOnlyPointSize);
    RenderLock lock(*this);
    sdFontSystem.beginUiOnly(renderer, kUiOnlyPointSize);
  }

  // Trigger first update
  requestUpdate();
}

void HomeActivity::onExit() {
  Activity::onExit();

  // 离开首页前把当前选中位置记到静态变量里, 供下次 onEnter 恢复。
  // 说明: 只有 ActivityManager 的 Replace 路径会走到这里(它会 exitActivity -> onExit, 然后
  //       goHome 时 make_unique 一个全新 HomeActivity, 成员全部重置, 所以必须靠这行接力);
  //       Push 路径不调 onExit —— 那种情况下本对象原封不动躺在活动栈里, 弹栈回来时
  //       selectorIndex 自然还是老值, 不需要额外处理。
  lastSelectorIndex = selectorIndex;
}

void HomeActivity::loop() {
  // Activity::loop();
  const auto& metrics = UITheme::getInstance().getMetrics();

  // [2026-10-08] SD 后台轮询: 放在 loop() 最前面, 保证每轮主循环都先检查一次。
  //   只有"开机没挂上卡"这一个场景会真正做事(内部有三条节流/放弃条件), 正常情况下
  //   这里是两次布尔判断就返回, 开销可忽略。挂上时会补读数据 + requestUpdate()。
  pollSdCardInBackground(metrics.homeRecentBooksCount);

  const bool testBrowserOpen = true;//测试界面
  // [2026-08-19] 最近书籍不再参与选择循环, base 恒为 0: 选择下标直接对应底部功能按钮
  // [2026-09-04 临时改动 2x2] 按钮数由 6 精简为 4。
  const int base = 0;
  // [2026-08-29] 网格数量改由 getMenuItemCount() 动态取, 不再写死 3x2=6。
  //   原因: 首页精简为 4 项后, 这里若仍按 6 格计算触摸命中, 而画面只有 4 格,
  //   点击区域会与屏上格子错位(按键导航不受影响, 触摸才会暴露)。
  //   用动态值可保证以后再改菜单项数时命中区自动同步, 不会再出现同类不同步 bug。
  const int kHomeGridCount = getMenuItemCount();
  auto activateSelection = [this, base] {
    if (selectorIndex < base) {
      onSelectBook(recentBooks[selectorIndex].path);
      return;
    }
    const int menuIndex = selectorIndex - base;
    switch (indexToMenuItem(menuIndex, false)) {
      case HomeMenuItem::RETURN_TO_READING:
        // [2026-08-24] 首页 "Book" 按钮改为「最近阅读」弹窗: 非空时弹出 RecentBooksPickerActivity
        //   让用户在最近书目里选一本再 Confirm 打开(而非像以前那样直接开最近第一本);
        //   空列表(没有任何最近书)时退回文件浏览器, 与原来的体验一致。
        if (!recentBooks.empty()) {
          activityManager.goToRecentBooksPicker();
        } else {
          onFileBrowserOpen();
        }
        break;
      case HomeMenuItem::FILE_BROWSER:
        onFileBrowserOpen();
        break;
      case HomeMenuItem::SCAN_QR_TRANSFER:
        activityManager.gotoVRCodeActivity();
        break;
      case HomeMenuItem::PHONE_PUSH:
        // [2026-11-12 SD 守卫] 云端列表拉取本身不吃 SD, 但下载落盘/已下载书籍记录/APP_STATE
        //   全依赖 SD 卡 —— 与本文件上方 4 个 SD 入口(Book/Folder/FileTransfer/OPDS)同口径,
        //   入口先过 requireSdCard(): 无卡时弹 "Please insert SD card" 并停留本页(Activity.cpp:97
        //   三段式: 已挂载零开销放行 / 未挂按需补挂 / 仍无卡弹窗 1.2s + requestUpdate 恢复),
        //   不再进入下方静默重启流程(原流程无卡时会重启→boot→ensureSdReadyForReopen 失败→
        //   静默回 Home 无任何提示, 实机 log 实证 ~5-8s 白等)。
        if (!requireSdCard()) break;
        // [2026-11-11 用户指令] 改像 VRCodeActivity 一样"打开即静默重启": 写 reopenType=19 +
        //   打开"启动中"跳板页(EmptyActivity, 标题=Cloud), 首帧上屏后由 EmptyActivity::onEnter
        //   统一 clearNavigationRecord + silentRestart(true); 重启后 main.cpp reopen 19 分支
        //   直进 PhonePushActivity(全新堆, 云端 TLS 拉取不吃 Home 会话碎片)。
        //   Home onEnter 已写 homesel=3(PHONE_PUSH 格), 重启不清 NVS → 后续退出回 Home 仍选中云端。
        NvsStore::instance().setReopenFile(19, "");
        activityManager.replaceActivity(std::make_unique<EmptyActivity>(
            renderer, mappedInput, /*titleId=*/StrId::STR_HOME_PHONE_PUSH));
        break;
      case HomeMenuItem::UPGRADE_APP:
        // [2026-08-22] Sync/App 二级页: 从原"跳 Settings"改为 goToSyncApp, 与新的 SyncAppActivity
        //   (src/activities/syncapp/SyncAppActivity.{h,cpp}) 入口对齐。Settings 仍由 SETTINGS_MENU 进入。
        activityManager.goToSyncApp();
        break;
      case HomeMenuItem::SETTINGS_MENU:
        onSettingsOpen();
        break;
      default:
        break;
    }
  };

  // [2026-09-04 临时改动 2x2] = 4(底部固定功能按钮, 最近书籍不再参与选择循环; 原为 6)
  const int totalCount = getMenuItemCount();

  // [2026-08-05 第四版] 四键统一走循环, 原 moveClamped(上下钳位) 已弃用删除 —— UP/LEFT 与 DOWN/RIGHT
  // 现在都用下面这一个 moveCyclic, 区别只在 forward 的 true/false(进/退一格)。

  // 【作用】沿一维序列挪一格, 首尾相接循环(wrap)。UP/LEFT 传 false(退一格), DOWN/RIGHT 传 true(进一格)。
  // 【入参】forward —— true = 下一个(Down / Right), false = 上一个(Up / Left)。
  // 【返回值】无。ButtonNavigator::nextIndex(i, n) = (i + 1) % n; previousIndex(i, n) = (i - 1 + n) % n,
  //           取模就是"绕回去"的来源; 仅当 totalCount<=1 或算出来没变化时放弃(requestUpdate 不触发刷屏)。
  auto moveCyclic = [&](bool forward) {
    if (totalCount <= 1) return;
    const int ni = forward ? ButtonNavigator::nextIndex(selectorIndex, totalCount)
                           : ButtonNavigator::previousIndex(selectorIndex, totalCount);
    if (ni == selectorIndex) return;
    selectorIndex = ni;
    NvsStore::instance().setHomeSelectedIndex(selectorIndex);  // [2026-10-14] 选择变更即落盘, 重启仍能回到本项
    requestUpdate();
  };

  // 作用: 把四个方向键接到统一的循环移动函数上。UP/LEFT 以 UP 的逻辑为准(退一格),
  //       DOWN/RIGHT 以 DOWN 的逻辑为准(进一格) —— 即"上/左往后、下/右往前"单一循环。
  //   调用: onPressAndContinuous(buttons, callback) = onPress(按下瞬间触发一次)
  //         + onContinuous(长按超过 continuousStartMs 后按 continuousIntervalMs 连发),
  //         保留长按连续移动的手感。首页强制 Portrait, 直接用 Up/Down/Left/Right, 不走 NavNext/NavPrevious。
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Up}, [&] { moveCyclic(false); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Left}, [&] { moveCyclic(false); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Down}, [&] { moveCyclic(true); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Right}, [&] { moveCyclic(true); });

  // 触摸滑动沿用与按键完全一致的语义: 上/左 = 退一格(moveCyclic false), 下/右 = 进一格(moveCyclic true),
  // 与上面四个方向键同一套循环逻辑, 避免"按键上=退、滑动上=进"这种反向错位。
  switch (mappedInput.wasSwipe()) {
    case MappedInputManager::SwipeDir::Up:
      moveCyclic(false);
      return;
    case MappedInputManager::SwipeDir::Down:
      moveCyclic(true);
      return;
    case MappedInputManager::SwipeDir::Left:
      moveCyclic(false);
      return;
    case MappedInputManager::SwipeDir::Right:
      moveCyclic(true);
      return;
    default:
      break;
  }

  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) backPressSeen = true;

  // [2026-09-05] Confirm 的释放沿同样会被跨 Activity 残留: 开机锁屏(BootLockActivity)输完
  // 密码最后一步是按 Confirm, goHome() 在手指还按着时就切进本页, 松开沿落在 Home 的第一次
  // loop() 上 -> activateSelection() 直接激活第 0 格("Book") -> 弹出 Recent Books 选择页。
  // 与 backPressSeen 同款守卫: 只响应"在本页内见过按下沿"的 Confirm 释放, 残留释放一律忽略。
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) confirmPressSeen = true;

  // Back is otherwise unused on the home menu: open the most recently read
  // book directly (recentBooks is most-recent-first and already pruned of
  // files missing from the SD card). backPressSeen guards against the stale
  // release of the Back press that closed the previous activity.
  if (mappedInput.wasReleased(MappedInputManager::Button::Back) && backPressSeen && !recentBooks.empty()) {
    onSelectBook(recentBooks[0].path);
    return;
  }

  // [2026-08-19] 最近书籍卡片不可选中: 触摸点击封面区域直接打开最近一本(等价于底部「返回阅读」按钮),
  // 不再设置 selectorIndex(选择循环现在只含底部功能按钮, 2x2 临时方案下为 4 个)。
  // [2026-11-25] 命中区域与 render() 的卡片下移(kHomeCoverTileTopGap=30)保持一致。
  if (!recentBooks.empty() &&
      mappedInput.wasTapInRect(0, metrics.homeTopPadding + kHomeCoverTileTopGap, renderer.getScreenWidth(),
                               metrics.homeCoverTileHeight)) {
    onSelectBook(recentBooks[0].path);
    return;
  }

  // [网格触摸 2026-08-05] 用与渲染相同的几何(GUI.homeMenuCellAtPoint)对底部网格做点命中,
  // 触摸落在哪个格子就选中/激活哪个, 与屏上网格一一对应(当前为 2 行 x 2 列)。
  // [2026-08-29] menuTop 与 render() 保持一致: 封面卡片底部 + 30(分隔线上方留白) + 30(分隔线到工具栏) = +60
  //   (2x2 期间曾收紧到 +32 给菜单区让高度, 现已恢复 3x2, 两边同步改回 +60)
  const int menuTop = metrics.homeTopPadding + metrics.homeCoverTileHeight + 60;
  const int menuHeight = renderer.getScreenHeight() - menuTop - metrics.buttonHintsHeight;
  const Rect menuRect{0, menuTop, renderer.getScreenWidth(), menuHeight};
  // 重新读取触摸坐标(覆盖卡片点击块已消费过一次 wasScreenTouchDown, 这里重新取当前点用于网格命中)
  int tx = 0, ty = 0;
  if (mappedInput.wasScreenTouchDown(tx, ty)) {
    const int cell = GUI.homeMenuCellAtPoint(menuRect, kHomeGridCount, tx, ty);
    if (cell >= 0) {
      const int absIdx = base + cell;
      if (selectorIndex != absIdx) {
        selectorIndex = absIdx;
        NvsStore::instance().setHomeSelectedIndex(selectorIndex);  // [2026-10-14]
        requestUpdate();
      }
      return;
    }
  }
  // 轻触(tap)命中则直接激活
  int tapX = 0, tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    const int cell = GUI.homeMenuCellAtPoint(menuRect, kHomeGridCount, tapX, tapY);
    if (cell >= 0) {
      selectorIndex = base + cell;
      NvsStore::instance().setHomeSelectedIndex(selectorIndex);  // [2026-10-14]
      activateSelection();
      return;
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) && confirmPressSeen) {
    activateSelection();
  }
}

void HomeActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  renderer.clearScreen();

  // [2026-09-12] 首页顶部标题栏: 按用户要求去掉产品名文字, 只保留右侧电池图标。
  //   title 传 nullptr → LyraTheme::drawHeader 不画标题文字。
  //   注意分隔线已与 title 解耦(见 LyraTheme.cpp drawHeader 末尾): 首页即使无标题也仍画底部分隔线,
  //   并按 titleVerticallyCentered=true 上移, 与下方图书封面留出间隙 —— 故本处不是"什么都不画"。
  //   第 5 参仍传 true: 全工程仅首页使用该标志, 现仅用于决定分隔线的上移偏移, 不再影响标题文字。
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.homeTopPadding}, nullptr, nullptr, true);

  // [2026-11-25] 封面卡片整体下移 kHomeCoverTileTopGap(30px): 与状态栏分隔线拉开距离
  //   (用户实测太近)。只移卡片, 菜单区定位(cardBottom/divider/menuTop)保持不动。
  //   [2026-11-25 撤回] 封面走默认占位图(Logo100 / 边框+书签): loadRecentBooks 已清空
  //   coverBmpPath, 不再加载/解码真实封面(首页真实封面功能整体移除, 见 loadRecentBooks)。
  bool coverRendered = false;
  bool coverBufferStored = false;
  bool bufferRestored = false;
  GUI.drawRecentBookCover(renderer,
                          Rect{0, metrics.homeTopPadding + kHomeCoverTileTopGap, pageWidth,
                               metrics.homeCoverTileHeight},
                          recentBooks, selectorIndex, coverRendered, coverBufferStored, bufferRestored,
                          nullptr);

  // [2026-09-04 临时改动 2x2] 精简为 4 项(2 列 x 2 行), 顺序与 menuItemToIndex/indexToMenuItem
  //   的下标严格对应: [0]Book [1]Folders [2]Settings [3]Cloud。
  //   隐藏项: Scan QR / Sync-App —— 二者已于 [2026-09-04] 迁入 SettingsActivity 设置列表
  //   (见 SettingsList.h::getDeviceSettingsList 末尾 "Sync / App" 分组 + 新增的 SettingAction 枚举值),
  //   不再回首页。恢复 3x2 时如需把 Sync/App 放回首页, 先从设置列表移除对应项, 顺序为
  //   返回阅读 / 文件夹 / 扫码传书 / 手机推送(Cloud) / Sync-App / 设置。
  //   注意: 图标数组必须与文案数组严格一一对应, 否则格子会"图文不符"。
  //   文案取值(lib/I18n/translations/english.yaml):
  //     STR_HOME_RETURN_READING="Book"、STR_BROWSE_FILES="Folders"、
  //     STR_SETTINGS_TITLE="Settings"、STR_HOME_PHONE_PUSH="Cloud"。
  std::vector<const char*> menuItems = {tr(STR_HOME_RETURN_READING), tr(STR_BROWSE_FILES), tr(STR_SETTINGS_TITLE),
                                        tr(STR_HOME_PHONE_PUSH)};
  // 图标顺序与上面 menuItems 一一对应。
  // [2026-08-05] 第 4 格「手机推送」原来用 CloudDownload(云下载), 语义偏"从云端拉",
  // 改成 Transfer —— 也就是文件传输(File Transfer)那套用的图标, 对应
  // src/components/icons/transfer.h 里的 TransferIcon, 在 LyraTheme::iconForName
  // 的 size==32 分支由 UIIcon::Transfer 映射过去。
  // [2026-08-19] 第 5 格「升级 APP / Upgrade App」: 先试 Wifi(语义不符、圆弧多显锯齿),
  //             再试 CloudDownload(云+向下箭头, 但 32px 位图显"脏/一坨"), 均不理想;
  //             最终用自绘的 UpdateApp(粗体向上箭头, src/components/icons/update.h) —— 几何简单、
  //             居中端正, 1bpp 下最不容易糊, 且"↑"直观表示 upgrade/update。UpdateIcon 已在
  //             LyraTheme::iconForName 的 size==32 分支映射, 可直接复用。
  // [2026-09-04 临时改动 2x2] 图标随上面 4 项精简: Book / Folder / Settings / Transfer(Cloud)。
  //   第 4 格 Cloud 沿用 Transfer 图标(文件传输那套, src/components/icons/transfer.h),
  //   理由见 2026-08-05 注释: 曾用 CloudDownload, 语义偏"从云端拉"且 32px 下显脏, 故改 Transfer。
  std::vector<UIIcon> menuIcons = {Book, Folder, Settings, Transfer};

  // [2026-08-19] 最近书籍不再参与选择循环, 选择下标直接对应底部功能按钮(2x2 临时方案下为 4 个)
  const int base = 0;
  const int gridSelectedIndex = selectorIndex - base;

  // [2026-08-19] 最近书籍卡片与底部工具栏之间插入分隔线: 分隔线位于封面卡片底部下方 30px,
  // 工具栏再位于分隔线下方 30px(左右边距 20)。menuTop 必须与 loop() 中的命中区域计算保持一致。
  // [2026-08-29] 恢复间距 30(2x2 时收紧到 16 是为了让正方形格子更大; 恢复 3x2 后按原样回到 30)。
  //   menuTop 必须与 loop() 中的命中区计算保持一致 —— 那边同样恢复为 +60。
  const int cardBottom = metrics.homeTopPadding + metrics.homeCoverTileHeight;
  const int dividerY = cardBottom + 30;
  const int menuTop = dividerY + 30;
  const int menuHeight = pageHeight - menuTop - metrics.buttonHintsHeight;
  // 作用: drawLine(x1, y1, x2, y2, state=true=画黑) 画一条水平分隔线(左右边距 20)
  // renderer.drawLine(20, dividerY, pageWidth - 20, dividerY, true);
  GUI.drawButtonMenu(renderer, Rect{0, menuTop, pageWidth, menuHeight}, static_cast<int>(menuItems.size()),
                     gridSelectedIndex, [&menuItems](int index) { return std::string(menuItems[index]); },
                     [&menuIcons](int index) { return menuIcons[index]; });

  const auto labels = mappedInput.mapLabels(recentBooks.empty() ? "" : tr(STR_RESUME), tr(STR_SELECT), tr(STR_DIR_LEFT),
                                            tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

#ifdef FLASH_SOFT_DU
  // [2026-11-10 骨架帧抑制] SD 还没挂上(且后台轮询未放弃)时【不推屏】: 此时 recentBooks 为空,
  //   推上去的是"无图书信息/无 SD 状态的骨架帧" —— 用户在这 ~1s 窗口内按键, 按键帧拿骨架台账
  //   做差分, 整屏 BW 白驱(视觉=整屏刷白)后屏上只剩菜单图标, 图书/SD 卡信息全无(实测现象)。
  //   内容照常画进帧缓冲, 但面板保持上一画面(开机 logo/设置页); 等 SD 挂载 + reloadSdBackedStores
  //   + loadRecentBooks 完成后的 requestUpdate 一次推出完整帧。无卡兜底: sdPollGaveUp 置位
  //   (kSdPollMaxAttempts 次用尽)后不再抑制, 恢复正常推屏, 不会永远冻在上一画面。
  if (!Storage.ready() && !sdPollGaveUp) {
    return;  // 骨架帧不上面板
  }
#endif
  renderer.displayBuffer();

  if (!firstRenderDone) {
    firstRenderDone = true;
    requestUpdate();
  }
}

// ---------------------------------------------------------------------------
// Home 菜单各动作的落地实现
//
// [SD 守卫 2026-07-31] 没插 SD 卡时 HomeActivity 照常显示(main.cpp 不再因 SD 失败而停机)，
// 但下面这些动作都要真正读写 SD 卡，所以每个入口先过一遍 requireSdCard()：
//   - 返回 true  : 卡就绪(或本次按需重新挂载成功) -> 正常跳转；
//   - 返回 false : 无卡 -> 基类已弹出 "Please insert SD card" 并安排重绘，这里直接 return，
//                  用户停留在 Home，不会进到一个空白/报错的界面。
// 唯独 onSettingsOpen() 不加守卫：设置项在无卡时仍可浏览与调整(仅保存会失败)，
// 拦住它反而让用户连"关机/亮度"这类不依赖 SD 的项都用不了。
// ---------------------------------------------------------------------------

void HomeActivity::onSelectBook(const std::string& path) {
  if (!requireSdCard()) return;  // 书本身就在 SD 上，无卡必然打不开
  activityManager.goToReader(path);
}

void HomeActivity::onFileBrowserOpen() {
  if (!requireSdCard()) return;  // 文件浏览器直接列 SD 根目录
  activityManager.goToFileBrowser();
}

// [2026-10-23 合并] 原 onRecentsOpen() 随 RecentBooksActivity 一并删除 —— 首页「最近阅读」格
//   早在 2026-09-04 精简为 4 格(Book/Folders/Settings/Cloud)时下线, 该函数已无任何调用点(死代码),
//   且它指向的 RecentBooksActivity(线框+图标样式)已被 RecentBooksPickerActivity(黑底反白)取代。
//   首页现在只有 "Book" 格一个最近阅读入口(HomeActivity::loop → activateSelection →
//   case HomeMenuItem::RETURN_TO_READING → activityManager.goToRecentBooksPicker())。

// [2026-08-13 修复] 本函数由 Home::loop() 调用(处于 Home 的 loop() 调用栈内)。
// 若用 goToSettings()(内部再同步调一次 loop()), 由于 inputMgr 的 pressedEvents 在本次
// update() 前不会被清零, 会重跑 Home::loop() -> 再次触发本函数 -> 无限递归(栈溢出) +
// 在当前 Activity 仍在栈上时销毁它(use-after-free)。改用 requestGoToSettings(): 仅置
// pending, 由外层 ActivityManager::loop() 在本次 Home::loop() 返回后安全消费切换。
void HomeActivity::onSettingsOpen() { activityManager.requestGoToSettings(); }

void HomeActivity::onFileTransferOpen() {
  if (!requireSdCard()) return;  // 文件传输(Wi-Fi/USB-MSC)的落地目标就是 SD 卡
  activityManager.goToFileTransfer();
}

void HomeActivity::onOpdsBrowserOpen() {
  if (!requireSdCard()) return;  // OPDS 下载的书要写到 SD 卡
  activityManager.goToBrowser();
}

#endif  // !E39P1_PREVIEW_HOME
