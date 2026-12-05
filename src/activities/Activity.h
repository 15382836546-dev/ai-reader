#pragma once

// ===========================================================================
// Activity.h — 活动（界面）基类声明
// ---------------------------------------------------------------------------
// 【文件作用】
//   定义所有 UI 界面（Activity）的抽象基类 Activity。每个界面（Home、文件浏览器、
//   各类阅读器、设置页等）都从它派生，重写 onEnter/onExit/loop/render 等虚函数，
//   由 ActivityManager 以"活动栈"方式统一调度（push/pop、主循环、刷新、手势）。
//   本文件只放声明；实现见同目录 Activity.cpp。
//
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <Logging.h>             → 日志宏 LOG_DBG/LOG_INF/LOG_ERR/LOG_WARN（模块标签+格式串），框架层调试输出。
//   <cassert>               → assert() 断言宏。
//   <memory>                → std::unique_ptr（活动栈所有权管理）、std::move。
//   <string>                → std::string（活动名、结果负载中的路径等）。
//   <utility>               → std::move / std::forward（完美转发）。
//   "ActivityManager.h"     → ActivityManager 单例（活动栈 push/pop、requestUpdate、goHome、goToReader…）；
//                              HomeMenuItem 枚举（NONE/FILE_BROWSER/RECENTS/OPDS_BROWSER/FILE_TRANSFER/SETTINGS_MENU）。
//   "ActivityResult.h"      → ActivityResult 结构体（isCancelled + ResultVariant 联合负载）、
//                              ActivityResultHandler 类型别名（= std::function<void(const ActivityResult&)>，子活动回调签名）。
//   "GfxRenderer.h"         → GfxRenderer 墨水屏渲染器（clearScreen/drawPixel/render…），Activity 持有其引用以绘制界面。
//   "MappedInputManager.h"  → MappedInputManager 输入映射管理器（wasListItemTouchedDown/wasListItemTapped…），把物理按键/触摸映射成逻辑列表交互。
//   "RenderLock.h"          → RenderLock RAII 渲染互斥锁（构造加锁、析构解锁、unlock()、peek()），保护 render 期间互斥。
//   "util/ScreenshotInfo.h" → ScreenshotInfo 类型（截图元信息），getScreenshotInfo() 返回之。
// ===========================================================================

#include <Logging.h>

#include <cassert>
#include <memory>
#include <string>
#include <utility>

#include "ActivityManager.h"  // for using the ActivityManager singleton
#include "ActivityResult.h"
#include "GfxRenderer.h"
#include "MappedInputManager.h"
#include "RenderLock.h"
#include "util/ScreenshotInfo.h"

class Activity {
  // ActivityManager 是活动栈的拥有者：它负责调用本类的 onEnter/onExit/loop/render，
  // 并通过 startActivityForResult/finish 维护活动栈。声明为 friend 使其能直接访问
  // 这些受保护/私有接口（无需为每个方法另开 public 通道）。
  friend class ActivityManager;

 protected:
  // 活动名，仅用于调试日志（onEnter/onExit/loop 默认打印），不参与业务判断。
  std::string name;
  // 墨水屏渲染器引用（非拥有）。所有绘制都经它（clearScreen/drawPixel/render 等）。
  // 以引用持有：渲染器由上层（main.cpp）创建，贯穿整个应用生命周期。
  GfxRenderer& renderer;
  // 输入映射管理器引用（非拥有）。把物理按键/触摸映射成逻辑交互（如列表点击）。
  MappedInputManager& mappedInput;

  // 当前待执行的子活动结果回调（由 startActivityForResult 设置），子活动 finish 后调用。
  ActivityResultHandler resultHandler;
  // 本活动 finish 时回传给上一层的负载（由 setResult 设置），交给创建时登记的 resultHandler。
  ActivityResult result;

 public:
  // 【作用】构造一个 Activity 基类实例，绑定身份与两个外部依赖（均为引用，必须
  //         由派生类在自己的成员初始化列表中透传，因为引用成员不能默认构造）。
  // 【入参】name        —— 活动名称，仅用于日志标识；
  //         renderer    —— 墨水屏渲染器引用，绘制界面用；
  //         mappedInput —— 输入映射管理器引用，处理按键/触摸用。
  // 【返回值】无（构造函数）。
  explicit Activity(std::string name, GfxRenderer& renderer, MappedInputManager& mappedInput)
      : name(std::move(name)), renderer(renderer), mappedInput(mappedInput) {}
  // 【作用】虚析构。保证通过基类指针释放派生类对象时，派生类析构函数被正确调用，
  //         避免资源泄漏。默认实现即可（= default）。
  // 【入参】无。
  // 【返回值】无。
  virtual ~Activity() = default;
  // 【作用】活动被推入栈顶、成为当前界面时由框架调用一次。应在此做首屏渲染与资源准备
  //         （如 drawUI）。基类默认仅打印进入日志。
  // 【入参】无。
  // 【返回值】无。
  virtual void onEnter();
  // 【作用】活动被 pop 出栈、不再是当前界面之前由框架调用一次。应在此释放独占资源
  //         （关闭文件句柄、释放缓冲区等）。基类默认仅打印离开日志。
  // 【入参】无。
  // 【返回值】无。
  virtual void onExit();
  // 【作用】活动处于栈顶时由框架反复调用，是主循环体。派生类必须 override 实现
  //         输入处理 / 状态更新 / 条件渲染。基类默认仅打印日志，不可直接用于业务。
  // 【入参】无。
  // 【返回值】无。
  virtual void loop();

  // 【作用】绘制"备用的下一帧"（离屏），可由框架在合适时机调用。传入 RenderLock
  //         以在渲染期间锁住渲染互斥量，避免与活动循环中的绘制并发冲突。
  // 【入参】RenderLock&& —— 渲染锁（RAII），作用域内独占渲染；传右值便于移动语义。
  // 【返回值】无。基类默认空实现（多数活动只在 loop() 内直接绘制）。
  virtual void render(RenderLock&&) {}

  // 【作用】请求框架刷新一次界面。转发到 ActivityManager::requestUpdate(immediate)。
  // 【入参】immediate —— true=立即触发刷新；false=推迟到当前 loop 迭代结束再刷新
  //            （合并多次请求、减少墨水屏刷新次数）。默认 false。
  // 【返回值】无。
  virtual void requestUpdate(bool immediate = false);

  // 【作用】请求一次立即刷新，并阻塞当前活动直到该帧渲染完成。
  //         适用于必须"先画完再继续"的同步场景。转发到 ActivityManager::requestUpdateAndWait()。
  // 【入参】无。
  // 【返回值】无。
  virtual void requestUpdateAndWait();

  // 【作用】告诉框架是否跳过 loop 之间的延时（默认不跳过）。
  //         返回 true 的活动（如动画/连续滚动）可提升响应速度，但更费电。
  // 【入参】无。
  // 【返回值】bool —— true=跳过 loop 延时；false=使用框架默认延时。
  virtual bool skipLoopDelay() { return false; }
  // 【作用】告诉框架是否阻止系统自动进入低功耗休眠。
  //         返回 true 的活动（如正在播放/长任务）保持设备常醒。
  // 【入参】无。
  // 【返回值】bool —— true=阻止自动休眠；false=允许自动休眠（默认）。
  virtual bool preventAutoSleep() { return false; }
  // 【作用】声明本活动是否为"阅读器"类活动。框架据此区分返回/手势行为
  //         （例如 Home 长按返回逻辑）。默认 false。
  // 【入参】无。
  // 【返回值】bool —— true=是阅读器活动；false=否。
  virtual bool isReaderActivity() const { return false; }
  // 【作用】本画面是否应抑制底部提示条的"点击合成按键"(main.cpp 每帧据此开/关
  //         MappedInputManager::setHintBarTapsEnabled)。默认 = isReaderActivity(),
  //         完整保留 2026-11-14 以来"阅读器正文关、其它画面开"的旧行为;
  //         需要豁免的画面(如 TXT 整页"正在索引"界面画了"退出"提示条)重写本函数。
  // 【入参】无。【返回值】bool —— true=抑制点击合成; false=放行。
  virtual bool suppressesHintBarTaps() const { return isReaderActivity(); }
  // 【作用】声明本活动是否自行调度"强制刷新"（forced refresh），而非由框架统一调度。
  //         返回 true 时框架不再插手其刷新节奏。默认 false（由框架统一调度）。
  // 【入参】无。
  // 【返回值】bool —— true=自行处理强制刷新；false=交给框架。
  virtual bool handleForcedRefresh() { return false; }
  // 【作用】声明本活动是否为 Home 主页活动。框架据此决定"返回 Home"后的栈行为。
  //         默认 false。
  // 【入参】无。
  // 【返回值】bool —— true=是 Home 活动；false=否。
  virtual bool isHomeActivity() const { return false; }
  // 【作用】声明本活动是否自行处理"返回 Home"的手势（如长按 Home 键）。
  //         返回 true 时框架不再做默认处理。默认 false。
  // 【入参】无。
  // 【返回值】bool —— true=本活动自己处理 Home 手势；false=交给框架默认逻辑。
  virtual bool handleHomeGesture() { return false; }
  // 【作用】返回本活动的截图元信息（ScreenshotInfo），供截图/投屏功能使用。
  //         默认返回空对象（不支持/无需截图元信息）。
  // 【入参】无。
  // 【返回值】ScreenshotInfo —— 截图信息；默认构造的空对象。
  virtual ScreenshotInfo getScreenshotInfo() const { return {}; }

  // 【作用】启动一个"子活动"（不销毁当前活动），子活动结束后通过其 resultHandler
  //         回调把结果回传。框架会在 resultHandler 执行完毕后自动调用 requestUpdate()
  //         重绘当前活动。等价于 Android 的 startActivityForResult。
  // 【入参】activity      —— 子活动实例（unique_ptr，所有权移交活动栈）；
  //         resultHandler —— 子活动 finish 时回调，签名 void(const ActivityResult&)。
  // 【返回值】无。
  void startActivityForResult(std::unique_ptr<Activity>&& activity, ActivityResultHandler resultHandler);

  // 【作用】设置本活动结束（finish）时回传给上一层活动的负载。
  //         框架在 pop 当前活动后会把这个 result 交给创建它时登记的 resultHandler。
  // 【入参】result —— 要回传的结果对象（右值引用，内部 std::move 接管）。
  // 【返回值】无。
  void setResult(ActivityResult&& result);

  // 【作用】结束本活动并 pop 回活动栈中的上一层（若存在）。等价于 Android 的 finish()。
  //         内部转发到 ActivityManager::popActivity()。
  // 【入参】无。
  // 【返回值】无。
  void finish();

  // 【作用】便捷方法：直接回到 Home 主页并把焦点定位到指定菜单项。
  //         转发到 ActivityManager::goHome(item)。属 API 迁移期兼容封装（TODO 将移除）。
  // 【入参】item —— 要直接进入的 Home 菜单项，默认 NONE（由当前栈顶自动推断）。
  // 【返回值】无。
  void onGoHome(HomeMenuItem item = HomeMenuItem::NONE);
  // 【作用】便捷方法：用给定路径打开一本书（启动阅读器）。
  //         转发到 ActivityManager::goToReader(path)。属 API 迁移期兼容封装。
  // 【入参】path —— 待打开书籍的文件路径。
  //         origin —— 本次会话的来源界面(见 ActivityManager.h 的 ReaderOrigin 枚举), 供阅读器
  //                    Back / 静默重启精确回到来处。默认 None(其它入口 → 回主页)。
  // 【返回值】无。
  void onSelectBook(const std::string& path, ReaderOrigin origin = ReaderOrigin::None);

 protected:
  // 列表触摸处理结果枚举。handleListTouch() 用它告诉调用方"本次触摸该怎么处理"。
  enum class ListTouchResult : uint8_t {
    None,      // 触摸没有落在列表区域内（调用方照常处理其它输入）
    Consumed,  // touchdown 命中并移动了高亮行（已自动 requestUpdate 重绘，调用方无需再画）
    Activated  // 一次 tap 落在某行上：selectedIndex 已更新为该行，调用方应执行"激活该行"的动作
  };

  // 【作用】可选列表屏的共享触摸处理：
  //          • touchdown（按下）命中列表 → 把高亮行移到命中行，并已请求重绘 → 返回 Consumed；
  //          • tap（抬起且未大幅移动）命中某行 → 更新 selectedIndex 为该行 → 返回 Activated，
  //            由调用方决定"激活"（如进入下级界面/弹菜单）；
  //          • 未命中列表 → 返回 None（调用方自行处理其它区域/输入）。
  //        命中行计算委托给 MappedInputManager（wasListItemTouchedDown/wasListItemTapped），
  //        本函数只负责状态更新与结果分类。
  // 【入参】selectedIndex —— 输入输出引用：当前高亮行；命中/激活时被更新为新行号。
  //         itemCount     —— 列表总项数（用于把坐标换算成行号）。
  //         listTop       —— 列表区域顶部的 y 坐标（像素）。
  //         listHeight    —— 列表区域高度（像素）。
  //         hasSubtitle   —— 列表项是否含副标题(影响每行的命中高度/行距)。
  //         rowStepOverride —— 可选, 自绘/自定义行高列表传【真实行距 px】(如 SD 浏览器 60);
  //                            <=0 = 沿用主题默认行距(Lyra 40)。绘制与命中必须用同一行距。
  // 【返回值】ListTouchResult —— None / Consumed / Activated（见上方枚举说明）。
  ListTouchResult handleListTouch(int& selectedIndex, int itemCount, int listTop, int listHeight, bool hasSubtitle,
                                  int rowStepOverride = -1);

  // ---------------------------------------------------------------------------
  // [2026-11-14 e39p1_touch] 列表视口: 滑动翻页时"选中项不动"
  //
  // 【作用】
  //   旧行为: 上/下滑动直接把 selectedIndex 改成"新页首项"(ButtonNavigator::
  //   nextPageIndex), 而绘制层又用 selectedIndex / pageItems 推导当前显示页 —— 于是
  //   手指一滑, 高亮就跳到新页第一项, 用户原本选中的项(如设置页的 Language)丢失。
  //   新行为: 滑动只滚动【视口】, selectedIndex 原封不动。listViewportStart_ 记住
  //   当前显示页首项, listViewportAnchor_ 记住冻结视口那一刻的 selectedIndex;
  //   一旦 selectedIndex 被方向键 / 触摸 tap / 长按连续翻页 / 代码改动(与 anchor
  //   不等), 视口自动失效并重新跟随 selectedIndex 所在页 —— 各界面因此【无需】在
  //   每一次改选中项的地方手动清标记。
  //
  //   [2026-11-14 二次修复] 失效必须是【一次性】的。旧实现只在 getter 里比较
  //   listViewportAnchor_ == selectedIndex, 失配时【不清除】这两个成员; 于是
  //   selectedIndex 一旦经首尾环绕(previousIndex(0,N)→N-1 / nextIndex(N-1,N)→0)
  //   又回到 anchor 值, 早已过期的视口会被"复活" —— 画的是旧页, 且选中项不在
  //   该页时主题层连选中框都不画(见 LyraTheme::drawList), 视觉上就是"按键了但
  //   页面没刷新"; 再按一下离开 anchor 才恢复。现改为: 任一 getter 发现失配就
  //   【永久清除】冻结状态, 之后无论怎么环绕都不可能再复活。
  //
  // 【DRAM】两个 int 均为【实例成员】(Activity 对象由 unique_ptr 在堆上分配),
  //   mutable 只放宽 const 方法内的写权限, 不新增任何全局/静态变量,
  //   .dram0.bss/.data/.noinit 零增量, 不触碰 dram-total 铁律。
  // ---------------------------------------------------------------------------
  mutable int listViewportStart_ = -1;   // -1 = 视口跟随 selectedIndex; >=0 = 当前显示页首项
  mutable int listViewportAnchor_ = -1;  // 冻结视口时的 selectedIndex 快照(自动失效判据)

  // 【作用】判定"独立视口"是否仍有效; 一旦失效就【一次性、永久】清除冻结状态。
  //         这是修「左右键首尾环绕后页面不刷新」的关键: 只比较不清除会让旧视口复活。
  // 【入参】selectedIndex —— 当前逻辑选中项(与冻结快照比对);
  //         itemCount     —— 当前列表总项数; <0 = 调用方未提供, 不做范围校验。
  // 【返回值】bool —— true=视口仍有效(调用方可返回 listViewportStart_); false=已失效/已清除。
  // 【线程】render 任务与 loop 任务都会调用本方法(两成员是 32 位对齐 int)。先写 anchor
  //         再写 start: 任何交错下"有效"都要求两者同时成立, 不会出现半更新态被误判为有效。
  [[nodiscard]] bool listViewportValid(int selectedIndex, int itemCount = -1) const {
    if (listViewportStart_ < 0) return false;
    // 作用: 比对冻结时的选中项快照 —— 不等说明用户已用方向键 / tap / 长按改过选中项。
    const bool anchorMatches = (listViewportAnchor_ == selectedIndex);
    // 作用: 列表内容重建(切目录 / 删除文件)后旧页首项可能越界, 越界一律作废, 防画空列表。
    const bool startInRange = (itemCount < 0 || listViewportStart_ < itemCount);
    if (anchorMatches && startInRange) return true;
    listViewportAnchor_ = -1;
    listViewportStart_ = -1;
    return false;
  }

  // 【作用】取当前应绘制的页首项下标, 供 drawList / 自绘列表 / 触摸行号换算使用。
  // 【入参】selectedIndex —— 当前逻辑选中项; pageItems —— 每页可见行数(须与绘制层口径一致)。
  // 【返回值】int —— 页首项下标, 恒为 pageItems 的整数倍(与主题层 i%pageItems 布局相容)。
  [[nodiscard]] int listPageStart(int selectedIndex, int pageItems) const {
    if (pageItems <= 0) return 0;
    // 作用: listViewportValid() —— 视口失配即永久清除, 避免首尾环绕复活旧视口。
    if (listViewportValid(selectedIndex)) return listViewportStart_;
    return (selectedIndex / pageItems) * pageItems;
  }

  // 【作用】专供 GUI.drawList(..., pageStartOverride) 使用: 存在独立视口时返回当前显示页
  //         首项; 否则返回 -1, 让主题层按 selectedIndex 走原有推导。调用方【无需知道】
  //         每页行数(自绘列表才用上面那个需要 pageItems 的 listPageStart())。
  // 【入参】selectedIndex —— 当前逻辑选中项(用于判断视口是否已自动失效);
  //         itemCount     —— 可选, 传入时可拦截"页首项已越界"的过期视口, 默认 -1 不做校验。
  // 【返回值】int —— >=0 页首项; -1 表示"无独立视口, 用默认行为"。
  [[nodiscard]] int listPageStartOverride(int selectedIndex, int itemCount = -1) const {
    return listViewportValid(selectedIndex, itemCount) ? listViewportStart_ : -1;
  }

  // 【作用】连续滚动型列表(非整页翻页, 如脚注列表)用: 冻结当前显示起点而不改
  //         selectedIndex。与 turnListPage() 共用同一对成员(同一个 Activity 不会
  //         同时使用两种滚动), 仍遵守"选中项一变就自动失效"的规则。
  // 【入参】offset —— 当前显示窗口的第一项下标; selectedIndex —— 冻结时的选中项快照。
  // 【返回值】无。
  void setListScrollOffset(int offset, int selectedIndex) {
    listViewportStart_ = offset;
    listViewportAnchor_ = selectedIndex;
  }

  // 【作用】取冻结的显示起点, 供连续滚动型列表的 render / 触摸命中换算使用。
  // 【入参】selectedIndex —— 当前逻辑选中项(与冻结快照比对判定是否失效)。
  // 【返回值】int —— >=0 冻结的显示起点; -1 = 视口已失效, 调用方按 selectedIndex 重新同步。
  [[nodiscard]] int listScrollOffset(int selectedIndex) const {
    return listViewportValid(selectedIndex) ? listViewportStart_ : -1;
  }

  // 【作用】滑动翻页: 只把视口前/后翻一页(首尾环绕), 不修改 selectedIndex。
  // 【入参】selectedIndex —— 当前逻辑选中项, 仅作快照不写回;
  //         totalItems —— 列表总项数; pageItems —— 每页可见行数;
  //         forward —— true=下一页(上滑), false=上一页(下滑)。
  // 【返回值】无。翻页结果写入 listViewportStart_ / listViewportAnchor_。
  // 【说明】不复用 ButtonNavigator::nextPageIndex: 它在 totalItems<=pageItems 时
  //         退化为"单项移动"并返回任意下标, 会让视口首项不再是 pageItems 的整数倍,
  //         与主题层 (i % pageItems) 的行 y 坐标口径错位。这里自行按页环绕。
  void turnListPage(int selectedIndex, int totalItems, int pageItems, bool forward) {
    if (totalItems <= 0 || pageItems <= 0) return;
    if (totalItems <= pageItems) {  // 单页: 无可翻页, 视口钉在 0
      listViewportStart_ = 0;
      listViewportAnchor_ = selectedIndex;
      return;
    }
    // 作用: 由当前视口首项反推页码, 与绘制层 selectedIndex/pageItems 同口径。
    //       若上一次冻结的视口已过期(选中项被改过), listPageStart() 会先永久清除它再回退默认页。
    const int currentPage = listPageStart(selectedIndex, pageItems) / pageItems;
    const int lastPage = (totalItems - 1) / pageItems;
    // 作用: 页码前/后移一页并在首尾环绕(与 ButtonNavigator 的 wrap 语义一致)。
    const int nextPage = forward ? (currentPage < lastPage ? currentPage + 1 : 0)
                                 : (currentPage > 0 ? currentPage - 1 : lastPage);
    listViewportStart_ = nextPage * pageItems;
    listViewportAnchor_ = selectedIndex;
  }

  // 【作用】显式清除视口冻结, 让绘制重新跟随 selectedIndex。用在【列表内容重建】
  //         (切换目录/刷新列表, 旧页首项可能越界) 与【按键导航】(方向键/长按连续翻页,
  //         用户期待视图立刻跟着选中项走, 尤其 0 ↔ N-1 首尾环绕) 两处。
  // 【入参】无。
  // 【返回值】无。
  void resetListViewport() {
    listViewportAnchor_ = -1;  // 先写 anchor: 与 listViewportValid() 同序, 避免半更新态
    listViewportStart_ = -1;
  }

  // ---------------------------------------------------------------------------
  // reloadSdBackedStores — 补读"SD 文件后端"的持久化数据（2026-10-08 新增）
  //
  // 【作用】
  //   把 main.cpp setup() 里那批 SD 后端的 loadFromFile() 再跑一遍。为什么要补读：
  //   setup() 现在只在 Storage.ready() 为真时才读(见 main.cpp 的 sdReadyAtBoot)，
  //   开机那一刻 SD 卡若还没应答 ACMD41(常见于上电初期，表现为 0x107)，那次读会被跳过，
  //   内存里 APP_STATE / RECENT_BOOKS / KOREADER / OPDS 全是空或默认值。
  //   等到卡真正挂上(用户点进 SD 入口时的按需挂载，或 HomeActivity 后台轮询挂载成功)，
  //   必须在这里补一次，否则会出现"插着卡但首页继续阅读一片空白"的假象。
  //
  // 【入参】无。
  // 【返回值】无。各 loadFromFile() 自身遇到文件缺失会静默返回 false，不抛异常。
  //
  // 【幂等性】可重复调用。重复调用只会把内存单例覆盖成同一份磁盘内容，无副作用。
  // ---------------------------------------------------------------------------
  void reloadSdBackedStores();

  // ---------------------------------------------------------------------------
  // requireSdCard — SD 卡守卫（2026-07-31 新增）
  //
  // 【作用】
  //   给"必须有 SD 卡才能干"的动作(浏览文件 / 最近阅读 / 文件传输 / OPDS / 打开书)做前置拦截。
  //   开机时 SD 卡缺失不再阻塞启动(main.cpp 的 SD 失败分支已放行)，HomeActivity 照常显示；
  //   只有当用户真正点到需要 SD 的功能时，才在这里拦下并提示 "Please insert SD card"。
  //   顺带做一次热插拔补救：卡若是开机后才插上的，这里会尝试重新挂载一次，成功则直接放行。
  //
  // 【入参】无。
  //
  // 【返回值】
  //   true  —— SD 已就绪(本来就好 / 本次重挂成功)，调用方可以继续执行原动作。
  //   false —— 仍无卡；此时提示弹窗已画出并已安排界面重绘，调用方应立即 return。
  //
  // 【用法】
  //   void HomeActivity::onFileBrowserOpen() {
  //     if (!requireSdCard()) return;          // 无卡 -> 弹窗 + 停留在 Home
  //     activityManager.goToFileBrowser();
  //   }
  // ---------------------------------------------------------------------------
  bool requireSdCard();
};
