#pragma once

#include <ArduinoJson.h>

#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <unordered_map>
#include <vector>

#include "activities/Activity.h"
#include "components/themes/BaseTheme.h"  // for UIIcon
#include "components/OptionPopup.h"        // for OptionPopup（长按菜单: 删除记录 / 删除记录和文件 / 退出到主页）
#include "network/ReaderApi.h"            // for CloudFileItem（唯一来源，与 ReaderApi 共用同一结构）
#include "util/ButtonNavigator.h"
#include "WifiCredentialStore.h"           // WIFI_STORE 宏 + WifiCredential::getInstance()/getLastConnectedSsid()/findCredential()/getCredentials()

// 【作用】云端列表异步加载的共享上下文：在 detached pthread（worker）与 UI 线程之间传递结果。
//         关键设计：worker 只持有本结构（通过 shared_ptr），绝不引用 Activity 本身的 this，
//         因此即使 Activity 在加载途中被销毁（用户按 Back 退出），worker 也不会访问悬空指针。
//         所有字段都受 mtx 保护，pthread 写、UI 线程读都在锁内，无数据竞争。
struct CloudLoadCtx {
  std::mutex mtx;                     // 保护下方全部字段。
  std::string deviceId;               // 请求用的设备 id（onEnter 时从 UI 线程拷入，之后只读）。
  std::vector<CloudFileItem> items;   // worker 拉取并解析好的列表，完成时移入。
  bool ok = false;                    // getCloudList 是否成功（true=拿到结果，可能为空）。
  bool ready = false;                 // worker 是否已完成（无论成功失败都置 true）。
  bool cancelled = false;             // Activity 已 onExit，worker 完成后丢弃结果、不搬迁。
  bool fatal = false;                    // 重试耗尽仍失败(true)：UI 显示"获取列表失败请重试"，且不再重试。
  bool noDeviceId = false;               // getDeviceId 取回空串或 "-1"(设备未绑定) → UI 提示"Please bind device first"。
  bool noWifi = false;                // 没有任何已存 Wi-Fi 凭据(无连接记录) → UI 提示"请先连接 Wi-Fi"。
  bool wifiConnectFailed = false;     // 有凭据但连接失败(AP 不在范围/认证失败/超时) → UI 提示"连接失败"。

  // 【2026-08-13 线程安全修复】Wi-Fi 凭据读取(WIFI_STORE.load 走 NVS, 内部 flash)必须在【主线程】完成,
  //   绝不能放进后台 pthread worker——本设备 SD 卡偶发 0x107 超时, 后台线程碰 FATFS 会与其他上下文的
  //   SD 访问并发 → FATFS/堆损坏 → Guru Meditation LoadStoreAlignment 崩溃(见崩溃日志)。
  //   故 startCloudListLoad(主线程) 先 loadFromFile + 解析出 ssid/password 拷入本结构, worker 只读、不碰 SD。
  std::string ssid;        // 主线程解析好的 Wi-Fi SSID（worker 只读）。
  std::string password;    // 主线程解析好的明文密码（worker 只读）。
  bool hasCred = false;    // 主线程是否解析出可用凭据（false → noWifi 提示"请先连接 Wi-Fi"）。
};

// 【作用】删除云端记录(及可选本地文件)的异步任务共享上下文：在 detached pthread（worker）与 UI 线程之间传递结果。
//         参考 CloudLoadCtx：worker 只持有本结构（通过 shared_ptr），绝不引用 Activity 的 this，
//         因此即使 Activity 在删除途中被销毁也不会访问悬空指针。所有字段受 mtx 保护，worker 写、UI 读都在锁内。
struct DeleteCloudCtx {
  std::mutex mtx;             // 保护下方全部字段
  std::string serial;         // 设备序列号, 作 ReaderApi::getDeviceId 入参
  std::string ids;            // 要删除的云端记录 id(取自同目录 bookId_<id> 标记, 缺则回退 item.id), 逗号分隔串
  bool removeFile = false;    // 是否一并删除本地文件(local_path)
  std::string filePath;       // 本地文件路径(local_path), removeFile 时删除
  int targetId = -1;          // 对应 CloudFileItem.id, worker 完成后 UI 据此从 cloudItems 移除该项
  bool done = false;          // worker 是否已完成(无论成败)
  bool success = false;       // 删除记录网络调用是否成功

  // 【2026-09-15 修复】删除 worker 之前【从不连 Wi-Fi】, 列表加载完射频已被 loadCloudListTrampoline
  //   在无待下载项分支关掉, 导致 deleteCloudItemTrampoline 直接 fetchUrl 时 "network down
  //   (WiFi.status=254, localIP=0.0.0.0)" 而失败。参照 CloudLoadCtx 同范式:
  //   Wi-Fi 凭据读取(WIFI_STORE.load 走 NVS)必须在【主线程】startDeleteCloudItem 完成, 拷入本结构;
  //   worker 只读、绝不碰 SD/NVS(防 LoadStoreAlignment 崩溃)。
  std::string ssid;        // 主线程解析好的 Wi-Fi SSID（worker 只读）
  std::string password;    // 主线程解析好的明文密码（worker 只读）
  bool hasCred = false;    // 主线程是否解析出可用凭据（false → noWifi）
  bool noWifi = false;        // 没有任何已存 Wi-Fi 凭据(无连接记录) → UI 提示"请先连接 Wi-Fi"
  bool wifiConnectFailed = false;  // 有凭据但连接失败(AP 不在范围/认证失败/超时) → UI 提示"连接失败"
};

class PhonePushActivity final : public Activity {
 public:
  // 【作用】构造 PhonePushActivity 实例。
  // 【入参】renderer    — 墨水屏渲染器引用，绘制界面用；
  //         mappedInput — 输入映射管理器引用，处理按键/触摸用。
  // 【返回值】无（构造函数）。
  explicit PhonePushActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("PhonePush", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  // 界面状态机
  enum class State {
    LOADING,  // 正在从云端拉取列表
    LIST,     // 列表已获取且非空
    EMPTY,    // 列表已获取但为空
    ERROR     // 拉取失败
  };

  ButtonNavigator buttonNavigator;
  State state = State::LOADING;
  int selectedIndex = 0;  // 当前高亮项在 cloudItems 中的下标
  std::vector<CloudFileItem> cloudItems;   // 已下载项(status==1)列表
  std::vector<CloudFileItem> pendingItems_; // 待下载项(status==0)列表,跳转下载界面时整体传入
  std::string errorMessage;  // ERROR 状态下展示给用户的文案

  // [2026-10-14 文字重叠修复] 上一次实际画到屏的"内容签名", state 或 errorMessage 任一变化即走全清预约
  //   (forceSoftClearNext 白刷, 仅消费一次), 消除 e-ink DU 差分刷在部分面板不刷白旧黑像素导致的同 Y 旧字残留叠加。
  //   [2026-10-22 v2.1] 白刷 = LUT_SOFT(LUT_GC 5 字节差), 全清过渡整屏白闪 ~600ms 不黑闪。
  //   初始值使首帧必全清(无害)。
  State lastRenderedState_ = State::LOADING;  // 状态机种类(LOADING/LIST/EMPTY/ERROR)
  std::string lastRenderedErr_;              // ERROR 态的文案(同态不同错因也会换字)

  // [2026-10-09 失败态"重试"确认键] 当前 ERROR 是否属于"可以再试一次"的失败(Wi-Fi 连不上 / 云端列表请求失败 /
  //   设备未绑定), 由 adoptLoadedItems() 在对应失败分支置 true。
  //   置 true 时: render() 底部确认键提示显示 tr(STR_RETRY)(中"重试"/英"Retry"/日"再試行"), loop() 收到
  //   Confirm 短按即调 reloadCloudList() 重跑一轮"连网 + 拉取"。
  //   置 false 时(典型: 无任何已存 Wi-Fi 凭据 noWifi): 重试救不回来(必须先去配网), 故既不显示也不响应,
  //   底部只留 Back, 与改动前行为一致。
  //   复位点: onEnter() / reloadCloudList(), 避免上一轮的可重试标志泄漏到新一轮。
  bool canRetry_ = false;

  bool loadAdopted_ = false;  // 云端列表结果是否已搬迁;保证 adoptLoadedItems 每轮加载只执行一次

  // [e39p1 低内存救急] 差分基准帧缓冲 _prevFb(~52KB) 回收标记: 进入云端列表拉取前释放以腾出 DRAM
  //   给 getDeviceId + getCloudList 的 TLS 握手(不释放时 largest 仅 ~7KB, 握手记录缓冲分配不到会超时/回退)。
  //   与 CloudBookDownloadActivity 同机制(首帧渲染之后在 loop() 释放, onExit 里 ensurePrevFrameBuffer + forceSoftClearNext 恢复)。
  bool prevFbReleased_ = false;     // _prevFb 是否已释放(释放后置 true, onExit 据此恢复)
  bool prevFbReallocated_ = false;  // _prevFb 曾被 render 重建(内容=全白), onExit 需走 ensure+全清恢复路径
  uint32_t enterMs_ = 0;           // onEnter 首帧上屏时刻(millis()), 作为释放 _prevFb 的延时基准

  // [2026-09-14 交接下载页·不再强恢复 _prevFb] 本 Activity 是否已在 adoptLoadedItems() 里
  //   replaceActivity 到 CloudBookDownloadActivity(把待下载项交接过去、自身随即销毁)。
  //   该路径下 onExit 【跳过】ensurePrevFrameBuffer()+forceSoftClearNext() 恢复, 原因有三:
  //     ① 下载页紧接着也要释放 _prevFb(给 TLS 握手腾 52KB 连续 DRAM), 这里刚 ensure 出来又被它释放, 纯属白干;
  //     ② 交接发生在"刚跑完 getCloudList 的 TLS 握手"之后, 此刻 DRAM 最碎(实测 largest≈30KB < 52KB),
  //        ensure 必然失败 → 旧逻辑直接 silentRestart(), 把整轮下载打断(日志: failed to restore _prevFb → Silent restart);
  //     ③ 画面正确性不依赖 _prevFb: 下载页自身进入后会 ensurePrevFrameBuffer()+forceSoftClearNext() 走白刷真·全清,
  //        无残影。[2026-10-14 更正] ActivityManager 切换已不再清黑屏/强制 GC, 此处不可再依赖它, 全靠下载页自清。
  //   非交接路径(用户按 Back / 手势回主页)仍走原恢复逻辑, 失败照样 silentRestart 兜底。
  bool handoffToDownload_ = false;

  // ── 异步加载（pthread）相关 ──────────────────────────────────────────────
  std::shared_ptr<CloudLoadCtx> loadCtx_;  // 加载上下文，Activity 与 worker 共享所有权。
  bool loadPending_ = false;               // 是否有列表加载已派发到 TaskWorker(替代原 loadThread_ 句柄闸门)

  // ── 长按菜单(删除记录 / 删除记录和文件 / 退出到主页)相关 ──
  OptionPopup menuPopup_;                  // 长按 Confirm 弹出的操作菜单(在原背景下叠加绘制, 不另开 Activity)
  bool menuWasActive_ = false;             // 上一帧弹框是否激活: 用于弹框关闭那帧吞掉"关闭键的释放", 避免误触打开
  // 【2026-09-15 修复】菜单若在本帧因 Confirm 选中而关闭, 标记"本次 Confirm 按下已被菜单消费",
  //   其随后的松开沿(wasReleased)必须被吞掉 —— 否则合成键(CMD:KEY c 经 injectButton 会保持
  //   SYNTH_HOLD_UPDATES=3 帧电平)的松开沿会落在菜单关闭数帧之后, 越过 menuWasActive_ 的单帧吞帧,
  //   落到 line 850 的 wasReleased(Confirm)->activateSelected(), 误把 txt 打开而不是触发 Delete Record。
  //   物理短按通常 1 帧内松手, menuWasActive_ 已能盖住; 此标志是更稳健的兜底(覆盖"菜单消费后长按/合成键晚松"情形)。
  bool menuConsumedConfirm_ = false;       // 菜单已消费本次 Confirm 按下沿, 需吞掉其松开沿, 避免误开文件
  std::shared_ptr<DeleteCloudCtx> deleteCtx_;  // 删除云端记录(及可选本地文件)的异步任务上下文(worker 完成后由 UI 回收)
  bool deleting_ = false;                      // 是否正在删除中(显示"删除中..."遮罩对话框); 结果回到后由 adoptDeleteResult 置 false 移除

  // [2026-09-15] 删除成功后延迟重载云端列表: 服务器删除有同步延迟, 刚删完立刻 getCloudList 可能拉到旧数据(被删项还在),
  //   导致界面短暂显示已删条目。故 adoptDeleteResult 成功分支只置位 + 记时, 由 loop() 计时到点(非阻塞)才真正 startCloudListLoad。
  bool pendingReload_ = false;        // 删除成功后待延迟重载列表(非阻塞, 不卡 UI / 不触发 task_wdt)
  unsigned long reloadAtMs_ = 0;     // 延迟重载的目标时刻(millis()), loop() 每帧比对

  // 【作用】worker 线程主函数（静态，不持有 this）。
  //         从 arg 取 shared_ptr<CloudLoadCtx>*，在 TLS 安全的 pthread 上下文里调用
  //         ReaderApi::getCloudList 拉取并流式解析列表，完成后在锁内写入 ctx->items 并置 ready。
  // 【入参】arg — std::shared_ptr<CloudLoadCtx>*（堆上），worker 取得后持有共享所有权直到返回。
  // 【返回值】nullptr。
  static void* loadCloudListTrampoline(void* arg);

  // 【作用】删除云端记录的 worker 线程主函数（静态，不持有 this）。
  //         从 arg 取 shared_ptr<DeleteCloudCtx>*：先取 device_id(ReaderApi::getDeviceId(serial)),
  //         再拼 Http::DELETECLOUDITEM?device_id=...&ids=... 调用 HttpDownloader::fetchUrl 删除记录。
  //         TLS/HTTPS 必须跑在 pthread/loopTask（raw-FreeRTOS 任务会 LoadProhibited），故走 TaskWorker。
  // 【入参】arg — std::shared_ptr<DeleteCloudCtx>*（堆上）。【返回值】nullptr。
  static void* deleteCloudItemTrampoline(void* arg);

  // 【作用】UI 线程在 loop() 中调用：若 worker 已完成（ctx->ready）且未被取消，
  //         把 ctx->items 按 status 拆分成 cloudItems(status==1) 与 pendingItems_(status==0)，
  //         再 requestUpdate()；若 pendingItems_ 非空则带该列表跳转 CloudBookDownloadActivity。
  //         全程在锁内读取 ctx 字段，且与 render 同属 UI 上下文，无并发访问的竞态。
  // 【入参】无。
  // 【返回值】bool —— true=本帧已触发界面临跳转(startActivityForResult)，loop 应直接 return 避免重复打开。
  bool adoptLoadedItems();

  // 【作用】在 detached pthread 里拉取云端列表（内部顺序调用 getDeviceId + getCloudList，二者同线程）。
  //         Wi-Fi 的【识别】(凭据 SD 读取 loadFromFile + 解析 ssid/password)在【主线程、本函数内】完成,
  //         结果拷入 ctx；【连接/关闭】在 worker 内完成（见 loadCloudListTrampoline）：
  //         无凭据直接置 noWifi 由 UI 提示"请先连接 Wi-Fi"；
  //         有凭据则 connectSavedWifiBlocking(ssid,password) 阻塞连上（扫描先行、setAutoReconnect(false)）；
  //         连上后拉云端数据；全流程结束无论成败都 WiFi.mode(WIFI_OFF)。
  //         本函数只在 onEnter 调用一次；loop 不再碰 Wi-Fi，只等 adoptLoadedItems 收结果。
  //         【线程安全】SD 卡读取只在主线程做, worker 只读 ctx 凭据、绝不碰 FATFS, 避免 LoadStoreAlignment 崩溃。
  // 【入参】无。【返回值】无。
  void startCloudListLoad();

  // 【作用】[2026-10-09 失败态"重试"] 把界面复位到与 onEnter 完全同款的"全新加载态", 再走一次 startCloudListLoad()。
  //        供 ERROR 态按下确认键(提示为 tr(STR_RETRY))时调用——重新连一次 Wi-Fi 并重新拉云端列表,
  //        用户不必退出本界面再进来。
  //        【为什么要先复位】首轮加载跑完后 loadPending_ 保持 true、loadAdopted_ 保持 true、loadCtx_ 仍持有旧
  //        ctx: 不复位的话 startCloudListLoad() 会被 `if (loadPending_) return` 闸门直接拦掉(刷新永远不派发),
  //        adoptLoadedItems() 也会因 loadAdopted_ 而拒绝采用新结果。复位项与 onDownloadActivityResult 的一致。
  // 【入参】无(读 state / canRetry_, 复位全部加载态成员)。
  // 【返回值】无(state 复位为 LOADING 并已 requestUpdate 画"获取列表中"首帧)。
  void reloadCloudList();

  // 【作用】CloudBookDownloadActivity finish(用户在下载界面按 Back 返回)后由 Activity 框架回调
  //         (主任务上下文, 与 loop() 同线程, 调用安全): 若本轮下载整轮全部成功(doneCount==total
  //         且 total>0), 主动重新拉取一次 ReaderApi::getCloudList 刷新本页列表——新下载完成的书籍
  //         服务器侧已置 status==1, 刷新后直接出现在列表里(可直接打开), 无需退出再重进本界面。
  //         有失败项/中途取消则不刷新: 服务器仍会返回 status==0 的失败项, 刷新会触发
  //         adoptLoadedItems 的"有 pending 项即自动跳回下载界面", 造成"按返回又被弹回"的死循环。
  // 【入参】result — 子界面回传的 ActivityResult, 负载应为 CloudDownloadResult(doneCount/total)。
  // 【返回值】无。
  void onDownloadActivityResult(const ActivityResult& result);

  // 【作用】点击某一项时触发：已下载项(status==1)且 type==FILE_TYPE_BOOK(0) 时用阅读器打开 local_path
  //         （文件不存在则弹 "File not found"，非书籍类型直接忽略）；未下载项(status==0)收集到
  //         pendingItems_ 并整体跳转 CloudBookDownloadActivity（由下载界面顺序下载 + 续传）。
  // 【入参】无（使用当前 selectedIndex）。【返回值】无。
  void handleSelection();

  // 【作用】长按 Confirm 弹出操作菜单(删除记录 / 删除记录和文件 / 退出到主页)。
  //         菜单在原背景下叠加显示(不另开 Activity), 由 render() 的弹框分支处理绘制与输入。
  // 【入参】无（使用当前 selectedIndex）。【返回值】无。
  void showItemMenu();

  // 【作用】启动"删除云端记录"后台任务(可选连带删除本地文件)。
  //         先取同目录 bookId_<id> 标记里的 id(缺则回退 item.id)作为 ids, 再提交到 TaskWorker 跑
  //         ReaderApi::getDeviceId + Http::DELETECLOUDITEM；worker 完成后由 adoptDeleteResult 收回结果。
  // 【入参】item — 要操作的云端项；removeFile — 是否一并删除 local_path 本地文件。
  // 【返回值】无。
  void startDeleteCloudItem(const CloudFileItem& item, bool removeFile);

  // 【作用】UI 线程每帧调用：若删除 worker 已完成, 按结果移除本地 cloudItems 对应项(及可选本地文件)并重绘。
  //         与 adoptLoadedItems 同机制: worker 在锁内置 done/success, 本函数在锁内读, 写完 cloudItems 再 requestUpdate。
  // 【入参】无。【返回值】bool —— true=本帧已处理删除结果(loop 应直接 return, 避免重复处理)。
  bool adoptDeleteResult();

  // 【作用】把整页(标题栏 / 顶部横幅 / 状态行 / 列表 / 底部提示)画进 frameBuffer, 但不推屏。
  //         render() 在普通态直接 displayBuffer; 弹框激活时先叠加 menuPopup_.render 再 HALF_REFRESH 保留背景。
  // 【入参】无。【返回值】无。
  void drawPageContent();

  // 【作用】当前选中项是否可打开（LIST 状态 + 下标合法 + type==FILE_TYPE_BOOK(0)）。
  //         render() 用它决定底部是否在 Back 旁边显示 Open 按钮提示。
  // 【入参】无。【返回值】bool — true=可打开。
  [[nodiscard]] bool isSelectedOpenable() const;

  // 【作用】根据业务类型返回列表图标位图（1-bit 预格式化位图，渲染器可直接 drawIcon）。
  // 【入参】item — 要判断的云文件项。
  // 【返回值】const uint8_t* — FILE_TYPE_BOOK(0) 用 txt64 位图；其它类型用 png64 位图。
  const uint8_t* iconForItem(const CloudFileItem& item) const;

  // [2026-08-27] 已移除云端列表封面解码(coverForItem/coverCache_): 列表项左侧统一用 iconForItem 业务类型图标。

  // 【作用】计算云端列表的【行步距(rowStride)】= 相邻两项顶部之间的垂直距离 = 线框高度 + 项间隙。
  //   为什么必须动态算: 文件名在中文/日文下会 fallback 到 >=14pt 的 SD CJK 字体, 行高远大于拉丁 10pt;
  //   本函数按【全部条目】解析后的实际字体行高取上界, 得到与当前语言/字体自适应的步距。
  //   [2026-09-17 需求] 项内容已简化为"图标 + 文件名"(移除类型名与 path 行), 故
  //   步距 = max(图标高 kCloudIconSize, 文件名行高) + 顶部内边距 + 底部内边距 + 项间隙 → 线框贴合内容。
  // 【入参】无(读本类的 cloudItems 与 renderer 的字体度量)。
  // 【返回值】int — 行步距(px); 列表为空 / 字体度量取不到时返回兜底值 kCloudRowHeight。
  // 【调用方】loop()(触摸/翻页换算)、drawPageContent()(分页指示)、drawCloudList()(实际绘制)——
  //   三处必须共用本函数, 否则分页指示 / 触摸命中会与绘制错位。
  [[nodiscard]] int cloudListRowStride();

  // 【作用】自定义绘制云端列表（替代 GUI.drawList）：每项在线框内画【图标 + 文件名】，二者
  //         【左对齐 + 垂直居中】；文件名最多 1 行，超长省略截断。选中项画圆角高亮框，未选中画灰线框。
  //         [2026-09-17 需求 v1] 已移除类型名与 SD 路径(path:...)两行, 每项只保留 图标 + 文件名 + 线框。
  //         [2026-09-17 需求 v2] 布局改为"垂直居中, 不要水平居中": 从线框左内沿起排(左对齐), 不再整体水平居中。
  //         仅作用于 PhonePushActivity，不影响其它共享 drawList 的列表。
  // 【入参】rect — 列表区域；itemCount — 总项数；selectedIndex — 当前高亮项（含滚动分页）。
  // 【返回值】无。
  void drawCloudList(const Rect& rect, int itemCount, int selectedIndex);
};
