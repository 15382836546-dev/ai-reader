#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "network/ReaderApi.h"  // CloudFileItem（状态==0 待下载列表的唯一来源）

// 【作用】
//   云端推送下载队列的"列表视图 + 顺序下载"界面。与旧版(自身起单个 DownloadTask 下载、依赖全局
//   DownloadQueue / DownloadScheduler)不同,本界面:
//     • 构造时直接接收 PhonePushActivity 经 getCloudList 取得的 status==0 列表(std::vector<CloudFileItem>),
//       不再接收单个 DownloadTask 入参;
//     • 进入后用【同一个 detached pthread】按列表顺序 for 循环逐个下载(复用 HttpDownloader::downloadToFileResume,
//       断点续传 + 完成后调 ReaderApi::setTaskFinish 通知服务器),下载完整个列表即结束;
//     • 自己维护"正在下载哪一项"的记录(.crosspoint/cloud_dl_state.json,记已完成项 id),
//       重进/重启后据此续传:有未完成记录则从首个未完成项继续,否则从 0 开始;
//     • 下载生命周期绑定本界面:onExit 置 cancel 让 worker 中止(self-clean,不引用 Activity this)。
// 【与 Activity 框架的关系】继承 Activity,重写 onEnter/onExit/loop/render。worker 只持有 DlState 共享上下文,
//   绝不引用 Activity this,Activity 销毁也安全(与既有"TLS 只在 pthread/loopTask"铁律一致)。
class CloudBookDownloadActivity : public Activity {
 public:
  // 【作用】构造列表视图:items 为 getCloudList 中 status==0 的待下载项(构造后由本界面全权下载)。
  // 【入参】renderer/mappedInput — 透传基类;items — 待下载的云端列表项(按值拷贝,内部持有)。
  // 【返回值】无(构造函数)。
  CloudBookDownloadActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::vector<CloudFileItem> items);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool skipLoopDelay() override { return false; }
  // 下载进行中保持 CPU 全速(240MHz): wolfSSL/TLS 与数据传输是 CPU 密集, 若进 low-power(10MHz)
  // 会慢 ~24×。FontDownload/OtaUpdate/SdFirmware 等传输类 Activity 都在活动期 preventAutoSleep,
  // 这里对齐它们。worker 结束(finished)或无 dl_ 时恢复正常省电。
  bool preventAutoSleep() override { return dl_ && !dl_->finished.load(); }

  // 【作用】拼接落盘路径 /cloud/<type_id>/<清洗后的书名>.txt(供外部如 PhonePushActivity 打开已下载项复用)。
  // 【入参】idStr — type_id 字符串形式; baseName — 书名(为空时调用方传 type_id)。
  // 【返回值】std::string — 完整落盘路径。
  static std::string makeCloudPath(const std::string& idStr, const std::string& baseName);

  // 每项下载状态(worker 写、render 读,均在 DlState 内加锁/mutex 保护)。
  enum ItemStatus : uint8_t {
    WAITING = 0,      // 排队中(尚未开始)
    DOWNLOADING = 1,  // 下载中(活动项)
    DONE = 2,         // 已完成(成功落盘 + 服务器 setTaskFinish 已确认 code==1)
    ERROR = 3,        // 失败(文件【未】落盘: 下载/改名/URL 解析失败, 或连不上 Wi-Fi)
    // [2026-09-08 UI 语义分离] 文件已完整落盘, 但服务器 setTaskFinish 未确认(网络错/5xx/非 code==1)。
    //   与 ERROR 的区别: 本地文件可用(用户能打开), 只是云端仍停在 pending —— 不该显示 "Failed" 误导用户;
    //   故单列一态, UI 显示 "Saved (pending)"。语义 = "提交待补": 不计入 doneCount(服务器未确认),
    //   也不写进 doneIds(避免下次被当成已完成而不再提交); 下次重进本界面会重新走一遍:
    //   书籍走 416(不重传字节) / localFileComplete 命中 -> 立即补提交 setTaskFinish(2026-12-02 逐项提交)。
    SAVED = 4,        // 已保存待确认(落盘成功=“下载完成”这一档, 服务器未确认, 不显示"已完成")
  };

 public:
  // 【作用】单线程 for 循环下载的共享上下文:worker 只持有本结构(shared_ptr),绝不引用 Activity this。
  //         进度类字段用 atomic(worker 写、render 读,跨线程无锁安全);cancel 为普通 bool(同既有 CloudDownloadCtx
  //         模式:仅 onExit 写 / worker 读,传 bool* 给 downloadToFileResume);status/doneIds 在各自 mutex 下访问。
  struct DlState {
    std::vector<CloudFileItem> items;     // 待下载列表(构造时拷入)
    std::atomic<int> current{-1};         // 当前正在下载的下标(-1=无)
    std::atomic<int> progressPct{0};      // 活动项进度百分比(0~100)
    std::atomic<size_t> totalBytes{0};    // 活动项总字节(仅展示)
    bool cancel = false;                  // onExit 置位 -> worker 中止下载(整轮取消)
    // [2026-08-25 Next 按钮 → [2026-12-02 用户指令] Confirm Next 入口已移除] "跳过当前项"请求:
    //   原主线程(loop)按下 Next 时置位, 与 cancel 配对。现 loop 的 Confirm 分支已删, 本字段
    //   无置位入口(恒 false), worker 的 skipCurrent 分流保留作防御(见 worker 内注释)。
    bool skipCurrent = false;             // 主线程写 / worker 读+清(与 cancel 同写读模式)
    // [2026-08-25 Next 按钮] 退出否决位: onExit 置位后永不清除。worker 处理 skip 请求前先查此位,
    //   界面已退出则一律按"整轮取消"处理——否则"按 Next 后立刻按 Back"的 pending skip 会让
    //   worker 误把退出当成跳过, 在后台继续下载整个列表。
    std::atomic<bool> exited{false};      // 主线程写(onExit) / worker 读
    std::atomic<bool> finished{false};    // for 循环结束(全部处理完或被取消)
    std::atomic<int> doneCount{0};        // 已完成(成功)项数
    std::vector<uint8_t> status;          // 每项状态(ItemStatus)
    std::vector<size_t> itemBytes;        // 每项总字节(下载开始由 worker 写入; render 只读, 与 status 同访问模式)
    std::mutex statusMtx;                 // 保护 status 向量
    std::vector<uint32_t> doneIds;        // 已完成项 id(记录持久化用)
    std::mutex doneMtx;                   // 保护 doneIds
    std::vector<std::string> finalPaths;  // 每项成功落盘/已存在文件的路径(setTaskFinish 上报用, 下标对齐 items)

    // [2026-09-01 逐项完成全刷协调] worker 与 loopTask 的"全刷周期"三向握手:
    //   termSeq  — worker 每把一项置为终态(DONE/ERROR/SAVED)后 +1(通知 UI 又有完成项要刷);
    //   uiAckSeq — loopTask 观察到 termSeq 变化并请求全刷后, 回写已认领的 termSeq 值(worker 据此等"已认领");
    //   uiPhase  — 0=网络期(_prevFb 已释放, 堆最大可用); 1=UI 全刷周期(_prevFb 已/将被重新分配 ~52KB)。
    //   worker 每次握手(下载/提交)前等"已认领 && uiPhase==0", 保证渲染的 52KB 分配不与 TLS 握手交错
    //   (否则 largest 被打散, wolfSSL 报 -112/-342 —— 见 waitUiRefreshCycle)。
    std::atomic<uint32_t> termSeq{0};    // worker 写 / loop 读+回写(uiAckSeq)
    std::atomic<uint32_t> uiAckSeq{0};   // loop 写 / worker 读
    std::atomic<int> uiPhase{0};         // loop 写 / worker 读

    // 【2026-08-13 线程安全修复】Wi-Fi 凭据读取(WIFI_STORE.load 走 NVS, 内部 flash)必须在【主线程】完成，
    //   本结构只持有主线程解析好、按值拷入的明文凭据, worker 只读、绝不碰 SD 卡——避免后台 pthread 并发访问
    //   FATFS 导致堆/FATFS 损坏 → Guru Meditation LoadStoreAlignment 崩溃。
    std::string ssid;        // 主线程解析好的 Wi-Fi SSID（worker 只读）。
    std::string password;    // 主线程解析好的明文密码（worker 只读）。
    bool hasCred = false;    // 主线程是否解析出可用凭据（false → 无法连网, 标所有项 ERROR）。
  };

 private:

  // 【作用】worker 入口(静态,不持有 this):从 heap 接管 shared_ptr<DlState>,逐项"下载→提交"流水:
  //         每项用 HttpDownloader::downloadToFileResume 下载/续传(已完整文件走 416 不重下),
  //         落盘成功后【立即】调 ReaderApi::setTaskFinish —— code==1 才标 DONE 并记入 doneIds +
  //         落盘记录, 未确认标 SAVED(下次重进补提交);cancel 置位即中止。
  // 【入参】arg — std::shared_ptr<DlState>*（堆上）。
  // 【返回值】nullptr。
  static void* downloadThreadEntry(void* arg);

  // 【作用】起 detached pthread worker(持 dl_ 的 shared_ptr 副本,Activity 销毁也不悬空)。
  // 【入参】无。【返回值】无。
  void spawnWorker();

  // 【作用】从 SD 记录恢复已完成项:读 .crosspoint/cloud_dl_state.json 的 done[] id 集合,
  //         把匹配项 status 标 DONE 并累加 doneCount(其余保持 WAITING,worker 会续下)。
  // 【入参】无(操作成员 dl_)。【返回值】无。
  void loadRecord();

  // 【作用】绘制整页列表(标题栏 + 每项状态[进度条行 + 状态/大小/文件名] + 底部按钮提示);全部完成后居中显示"No download items"。
  // 【入参】RenderLock&& — 渲染互斥锁。【返回值】无。
  void renderList(RenderLock&& lock);

  std::shared_ptr<DlState> dl_;          // 下载共享上下文(worker 与 UI 共享)
  std::vector<CloudFileItem> items_;     // 构造时接收的待下载列表

  // UI 节流 / 列表滚动状态。
  int scrollOffset_ = 0;
  // [2026-12-01 需求] 列表分页: 任务行超过一屏时, Up/Left = 上一页, Down/Right = 下一页。
  //   行高随状态动态变化(DOWNING 行含进度条更高, 完成后变矮), 翻页用"路径栈"而非布局重算:
  //   下翻时 loop() 把当前页首压入 pageStartStack_, 上翻弹栈还原页首 —— 变行高下也能精确回退。
  //   renderLastVisible_ 由 render 任务在 renderList 末尾回写(首个装不下项的视觉位置), loop 只读
  //   (int 单字, 与既有 scrollOffset_ 的跨任务访问模式一致)。
  int renderLastVisible_ = 0;            // render 写 / loop 读: 可见区间为 [scrollOffset_, renderLastVisible_)
  std::vector<int> pageStartStack_;      // loop 独占写(主任务): 翻页路径栈, 空栈 ⇔ 正在第一页
  uint32_t lastDrawMs_ = 0;
  int lastN_ = -1;
  int lastCurrent_ = -2;
  int lastProgress_ = -1;
  int lastDoneCount_ = -1;
  bool lastFinished_ = false;

  // [e39p1 低内存救急 2026-08-31] 差分基准帧缓冲 _prevFb(51.75KB) 回收标记: 进入下载前释放以腾出 DRAM
  //   给 TLS 握手 / 下载缓冲, 退出时按需恢复。与 CrossPointWebServerActivity / PhoneTransferActivity 同机制
  //   (peer 实现: 首帧渲染之后在 loop() 释放, onExit 里 ensurePrevFrameBuffer + forceFullClearNext 恢复)。
  bool prevFbReleased_ = false;   // _prevFb 是否已释放(释放后置 true, onExit 据此恢复)
  uint32_t enterMs_ = 0;          // onEnter 首帧上屏时刻(millis()), 作为释放 _prevFb 的延时基准
  uint32_t dlStartedMs_ = 0;   // spawnWorker 真正起下载的时刻(millis()), 仅日志(释放成功后才起下载)   // 下载 worker 启动时刻(millis()), 供 loop() 判定"首帧渲染之后"才释放

  // [2026-09-01 逐项完成全刷] 下载进行中每有任务进入终态(DONE/ERROR)即【全刷】一次, 让该项状态从
  //   Downloading 实时变 Done/Failed 上屏(原先只在整轮结束才刷终帧)。全刷会把已释放的 _prevFb 重新
  //   分配回来(~52KB), 渲染【确认完成】后由 loop() 重挂释放周期再释放, 给下一项 TLS 握手腾回内存。
  int lastDrawnTerminal_ = 0;               // 上次绘制的终态(DONE/ERROR)项数(检测"又完成一项")
  int lastDrawnCurrent_ = -1;               // 上次绘制时正处于 DOWNLOADING 的项下标(检测"又有一项进入下载态")
  // [2026-11-21 进度条 5% 步进刷新] 上次触发重绘时的进度步进值(progressPct/5)。loop() 据此把
  //   下载中项的重绘节流到"每前进 5% 刷一次"(每项至多 21 次), 进度 atomic 每 chunk 的细粒度
  //   更新不直接触发刷屏, 避免 e-ink 刷新过频。
  int lastProgressStep_ = -1;
  // [2026-11-21 低堆节流] 上次进度步进重绘时刻(ms)。步进变化的重绘额外要求距上次 >= 2.5s,
  //   避免高频重绘与 worker 的 TLS 握手/传输在时间轴上高频交织把 largest 连续块"钉死"变小。
  uint32_t lastProgressRedrawMs_ = 0;
  std::atomic<uint32_t> renderDoneSeq_{0};  // render() 完成计数(displayBuffer 返回后递增, render 任务写)
  uint32_t redrawReqSeq_ = 0;               // 最近一次绘制请求时的 renderDoneSeq_ 快照(超过它=该次渲染已完成)
  bool workerSpawned_ = false;              // 下载 worker 只起一次(重挂的释放周期只回收内存, 不重复 spawn)
  bool prevFbReallocated_ = false;          // _prevFb 曾被全刷重建(内容=全白), onExit 需走 ensure+全清恢复路径

  static constexpr const char* kStatePath = "/.aireader/cloud_dl_state.json";
  static constexpr int kRowH = 120;      // 列表行高(与旧版一致)
  static constexpr int kInnerPad = 10;
  static constexpr int kTopPad = 25;
  static constexpr int kBottomPad = 25;
};
