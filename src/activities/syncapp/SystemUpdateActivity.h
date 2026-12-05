#pragma once

// ===========================================================================
// SystemUpdateActivity.h — "System Update" 升级界面
// ---------------------------------------------------------------------------
// 【文件作用】
//   从 SyncAppActivity 的 "System Update" 行进入的二级页(用户 2026-08-24 要求)。
//   进入即连网查询(参考 PhonePushActivity 联网方式): 主线程在 startFetch() 内从 WIFI_STORE 取凭据
//   (优先 getLastConnectedSsid + findCredential, 退而 getCredentials().front()), worker 内
//   connectSavedWifiBlocking 主动连网; 仅当无凭据时才提示"请连接 Wi-Fi"(RETRY 态)。
//   查询按返回结果分流:
//     • code==1  → 有更新: 版本胶囊行(Current→New 圆角胶囊) + "更新信息"卡片(发布日期/
//                  固件文件/下载版本, 均 ASCII/数字或固定文案) + "更新须知"卡片(三条固定
//                  文案), 确认按钮="Confirm", 点击后下载 data.url 到 SD 卡并实时显示进度。
//                  [2026-12-03 UI v8·路线 A] data.message 不再解析/渲染(服务端动态中文会
//                  缺字变豆腐), 字体全程 flash-only(onEnter 卸载 SD 字体, 见 cpp)。
//     • code==0  → 已是最新: 居中提示 "You are on the latest version <当前版本>"。
//     • 超时 / Wi-Fi 未连接 → 确认按钮变 "Retry"; 重试时 Wi-Fi 未连则先连 Wi-Fi,
//                  已连则重新访问接口。
//
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <memory>     → std::shared_ptr / std::make_shared(UpdateCtx 在 worker 与 UI 线程间共享所有权, 避免悬空)。
//   <mutex>      → std::mutex / std::lock_guard(保护 UpdateCtx 字段, worker 写 / UI 读都在锁内)。
//   <atomic>     → std::atomic<int/size_t/bool>(下载进度 / 完成标记, 无锁高频读写)。
//   <string>     → std::string(更新文案 / 版本号 / 下载地址)。
//   "Activity.h"          → Activity 基类: onEnter/onExit/loop/render(RenderLock&&) 等虚函数;
//                            renderer / mappedInput 引用; requestUpdate()/finish() 触发重绘/退栈。
//   "network/ReaderApi.h" → ReaderApi::getUpdateInfo() —— 取更新信息(返回原始 JSON 文本, 空串=失败)。
//   "WifiCredentialStore.h" → WIFI_STORE 宏(WifiCredentialStore::getInstance()): load()/getCredentials()
//                            取已存 Wi-Fi 凭据(NVS 后端, 主线程读, worker 只读)。
// ===========================================================================

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

#include "activities/Activity.h"
#include "WifiCredentialStore.h"
#include "network/ReaderApi.h"
#include "SilentRestart.h"  // [导航记录 2026-10-12] kNav* 路径常量 + recordNavigation(): 返回目标由调用方经构造参数传入(与 VRCode/CrossPointWebServerActivity/PhoneTransfer 同款)

// 【作用】更新查询 / 下载的共享上下文: 在 TaskWorker 后台 pthread 与 UI(loopTask) 之间传递结果。
//         关键设计: worker 只持有本结构(通过 shared_ptr), 绝不引用 Activity 的 this,
//         即使界面在加载途中被销毁(Back 退出), worker 也不会访问悬空指针。
//         所有字段受 mtx 保护; 进度类高频字段用 std::atomic 免锁。
struct UpdateCtx {
  std::mutex mtx;                 // 保护下方"结果判定"字段(ready/message/version/url/各 bool 标志)。
  bool ready = false;             // worker 是否已完成查询(无论成败都置 true)。
  bool cancelled = false;         // Activity 已 onExit, worker 完成后丢弃结果、不搬迁。

  // 查询结论(互斥): 仅其一为 true
  bool hasUpdate = false;         // code==1 且 url 非空 → 有可用更新。
  bool isLatest = false;          // code==0 → 已是最新。
  bool wifiNotConnected = false;  // 无凭据 / 连不上 Wi-Fi → UI 提示"请连接 Wi-Fi"。
  bool fetchFailed = false;       // 已连上但 getUpdateInfo 空 / 解析失败 / code 异常 → 重试。

  // [2026-12-03 UI v8·路线 A] message 字段整体移除: 服务端动态中文不再解析/渲染(用户拍板
  //   "message 不显示", 豆腐问题从源头根治)。改存下方三个 ASCII/数字字段供信息卡片展示。
  std::string releaseDate;        // data.time(unix 秒, 服务端时钟)转 UTC+8 的 "YYYY-MM-DD"(worker 算好)
  std::string platform;           // data.platform 原串("device0"/"device1"/...), UI 映射为国内版/国外版
  std::string fwFile;             // data.url 取最后一段文件名(如 "firmware.bin", 纯 ASCII)
  std::string version;            // data.version(有更新时)。
  std::string url;                // data.url(下载地址, 有更新且非空才认为可下)。

  // 下载进度(原子, 高频读写, 不经 mtx)
  std::atomic<int> progressPct{0};   // 下载百分比 0~100
  std::atomic<size_t> totalBytes{0}; // 下载总字节(供未来扩展显示大小)
  std::atomic<bool> downloadDone{false};
  std::atomic<bool> downloadFailed{false};
  // [2026-11-09 SD 读写失败细分] downloadFailed 且本标志为 true = HttpDownloader 返回 FILE_ERROR
  //   (本地 open/mkdir 写盘失败, 典型: 静默重启回设置后 SD 未挂载, Storage 全部透传 SdFat 无守卫,
  //   mkdir/exists/open 静默 false)。RETRY 态据此显示"关机重新拔插 SD 卡再重试"专用文案,
  //   区别于 HTTP_ERROR(网络中途断开, 走断点续传文案)。worker 写 / render 读, 原子。
  std::atomic<bool> downloadFileError{false};
  // [2026-09-08] cachedSkip 成员删除: 每次触发下载都先 purgeCloudFirmwareBins() 清缓存整包重下,
  //   不再存在"已缓存跳过下载"状态(用户 2026-09-08 要求)。

  // 刷写进度(原子): 下载完成后用户确认"立刻更新", 后台把 SD 固件写入 OTA 分区。
  std::atomic<int> applyPct{0};      // 刷写百分比 0~100(由 applyTrampoline 经 OtaUpdater 进度回调更新)
  std::atomic<bool> applyDone{false};   // 刷写+校验+otadata 写成功
  std::atomic<bool> applyFailed{false}; // 刷写失败(无 OTA 分区/读文件失败/写失败/镜像校验失败)
  // 中止后台下载标志: 由 onExit(UI 线程)置 true, 由 HttpDownloader(worker 线程)读。
  // 必须是普通 bool —— HttpDownloader::downloadToFile 的 cancelFlag 形参是 bool*,
  // std::atomic<bool>* 不能隐式转 bool*(会编译失败); 简单的 cancel 标志在 ESP32 双核上
  // 用普通 bool + relaxed 访问足够(单写 onExit / 单读 worker), 无需原子。
  bool cancel = false;

  // Wi-Fi 凭据: 由主线程(本界面 onEnter/重试)从 WIFI_STORE 解析好拷入, worker 只读、不碰存储。
  std::string ssid;
  std::string password;
  bool hasCred = false;

  // [2026-11-10 移除] 原 Wi-Fi 状态缓存字段 wifiWasConnected/connectedSSID 已随顶部状态行
  //   (wifiStatusLine)一并删除: 它们唯一用途是给状态行兜底显示"刚连过 <SSID>",
  //   状态行取消后成为死代码。

  // [2026-09-12 移植 CloudBookDownloadActivity] 全刷周期三向握手闸门(worker 与 loopTask 协调 _prevFb 释放):
  //   termSeq  — loop 触发一次全刷(渲染重建 _prevFb ~52KB)即 +1;
  //   uiAckSeq — worker 认领 termSeq 后回写;
  //   uiPhase  — 0=网络期(_prevFb 已释放, 堆最大可用); 1=UI 全刷周期(_prevFb 被重建)。
  //   worker 每次 TLS 握手前等"已认领 && uiPhase==0", 保证渲染的 52KB 分配不与握手交错把 largest 打散(wolfSSL -112/-342)。
  std::atomic<uint32_t> termSeq{0};
  std::atomic<uint32_t> uiAckSeq{0};
  std::atomic<int> uiPhase{0};
};

class SystemUpdateActivity final : public Activity {
 public:
  // 【作用】构造 SystemUpdateActivity 实例, 只需把名字 + renderer/mappedInput 透传给基类。
  //   真正的查询在 onEnter() 才发起(保证进入时与网络状态一致)。
  //   [2026-10-12 导航记录解耦] 新增 returnNavPath / returnListIndex: 由【调用方】在跳转时传入
  //     "上一个页面"路径常量(设置列表传 kNavSettings)与列表选中项索引, 供本页 onExit 触发静默重启时
  //     恢复到该页面(而非写死回主页) —— 对齐 VRCode / CrossPointWebServerActivity / PhoneTransfer 的同款机制。
  // 【入参】renderer    —— 墨水屏渲染器引用, 绘制界面用;
  //         mappedInput —— 输入映射管理器引用, 处理按键用;
  //         returnNavPath   —— [导航记录] 退出驱动重启时回到的"上一个页面"路径常量(默认 kNavHome);
  //         returnListIndex —— [导航记录] 该页面列表的选中项 0-based 索引(默认 -1=非列表/无选中)。
  // 【返回值】无(构造函数)。
  explicit SystemUpdateActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                const char* returnNavPath = kNavHome, int32_t returnListIndex = -1)
      : Activity("SystemUpdate", renderer, mappedInput),
        returnNavPath_(returnNavPath), returnListIndex_(returnListIndex) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

  // [2026-11-12 用户指令·补漏] 查询/下载/刷写期间暂停"定时关机"计时器(main.cpp:2207 的
  //   lastActivityTime 重置条件之一就是 activityManager.preventAutoSleep())。此前本类【没有】
  //   override —— 下载/刷写中用户不碰设备, POWCHECK=1 env 固定 1 分钟即被 enterDeepSleep
  //   掐断(OTA 更新必败), 其它 env(NVS 默认 5 min)慢网大包同样会撞上; APPLYING(esp_ota_write
  //   刷 OTA 分区)中途断电更是白做。覆盖五个"机器正忙"态:
  //     LOADING(查询) / PREPARING(TLS 预热) / DOWNLOADING(下载) / APPLYING(刷写) / APPLY_DONE(即将重启);
  //   HAS_UPDATE/LATEST/RETRY/DOWNLOAD_DONE/APPLY_FAILED 等待用户输入, 不覆盖(计时照走, 合理)。
  bool preventAutoSleep() override {
    return state_ == State::LOADING || state_ == State::PREPARING || state_ == State::DOWNLOADING ||
           state_ == State::APPLYING || state_ == State::APPLY_DONE;
  }

 private:
  // 界面状态机
  enum class State {
    WAIT_NETWORK,  // (保留兼容性) 旧"被动等待外部连网"态; 现 onEnter 即主动连, 该状态不再被进入。
    LOADING,       // 正在查询更新
    HAS_UPDATE,    // code==1: 有更新, 待确认下载
    LATEST,        // code==0: 已是最新
    RETRY,         // 查询失败(超时 / Wi-Fi 未连): 确认按钮变 Retry
    PREPARING,     // [2026-09-05] 已确认更新, 先刷出 "Updating..." 提示再真正启动下载/刷写。
                   //   存在的理由: startDownload() 内 wifiRequestActive() + DNS 预热 + TLS 握手
                   //   可能耗时数秒, 期间旧画面(HAS_UPDATE)一动不动, 用户会误以为死机。
                   //   本态由 loop() 在 kPrepareHoldMs 后自动转入 DOWNLOADING / APPLYING。
    DOWNLOADING,   // 正在下载 url, 显示进度
    DOWNLOAD_DONE, // 下载完成(弹框: 是否立刻更新)
    APPLYING,      // 正在把 SD 固件刷写进 OTA 分区(esp_ota_write)
    APPLY_DONE,    // 刷写完成, 即将重启进新固件
    APPLY_FAILED,  // 刷写失败
  };

  State state_ = State::WAIT_NETWORK;
  std::shared_ptr<UpdateCtx> ctx_;   // 查询/下载上下文, Activity 与 worker 共享所有权。
  bool resultAdopted_ = false;       // 查询结果是否已搬迁(保证 adoptResult 每轮查询只执行一次)。

  // [2026-10-14 文字重叠修复] 上一次实际画到屏的"内容签名", 任一字段变化即走全清预约
  //   (forceSoftClearNext 白刷, 仅消费一次), 消除 e-ink DU 差分刷在部分面板不刷白旧黑像素导致的
  //   同 Y 旧文案残留叠加。[2026-10-22 v2.1] 白刷 = LUT_SOFT(LUT_GC 5 字节差), 过渡白闪 ~600ms。
  //   初始值使首帧必全清(无害)。
  State lastRenderedState_ = State::LOADING;  // 状态机种类(WAIT_NETWORK/LOADING/.../APPLY_FAILED)
  bool lastRenderedWifiNotConn_ = false;      // RETRY 态文案分支: 是否因 Wi-Fi 未连
  bool lastRenderedFailDownload_ = false;     // RETRY 态文案分支: 失败来自下载阶段

  // [2026-12-03 UI v8e] 下载 / 刷写进度的重绘节流缓存(10% 步进制, 替换旧 5 档制)。
  //   lastStage_      —— 下载进度上次重绘时的步进档数(0~10), loop 里与 progressPct/kPctStep
  //                        比较, 只有档数变化才 requestUpdate(); 渲染显示 lastStage_*10,
  //                        避免"重绘请求在 20% 发出、渲染时 pct 已到 23%"出现档间值。
  //   lastApplyStage_ —— 刷写进度(applyPct)的同款档位缓存, 与下载分开记, 互不干扰。
  //   两者在 startDownload() / startApply() 里复位为 0(从 0% 起画)。
  int lastStage_ = 0;
  int lastApplyStage_ = 0;

  // [2026-09-08] _prevFb(差分基准帧)释放追踪: 下载/刷写是重 TLS + OTA 写操作, 内存压力大
  //   (e39p1 无 PSRAM, 全 DRAM 300KB), 参考 CloudBookDownloadActivity 在下载期释放 ~52KB 连续 DRAM
  //   给外部下载/刷写腾空间; onExit 统一 ensurePrevFrameBuffer + forceSoftClearNext 恢复。
  bool prevFbReleased_   = false;  // _prevFb 是否已释放
  bool prevFbReallocated_ = false; // 渲染曾把 _prevFb 重建回来(内容=全白), onExit 需 ensure+全清恢复

  // [2026-10-12 导航记录解耦] 返回目标: 由调用方在跳转时传入"上一个页面"路径常量(设置列表传 kNavSettings)
  //   与列表选中项索引, 供本页 onExit 触发静默重启时恢复到该页面(而非写死回主页) —— 与 VRCode /
  //   CrossPointWebServerActivity / PhoneTransfer 同款机制。父界面默认 kNavHome / -1(无明确父页场景)。
  const char* returnNavPath_ = kNavHome;  // 返回目标界面路径(默认主页)
  int32_t returnListIndex_ = -1;           // 返回目标列表的选中项索引(默认 -1=非列表/无选中)

  // [2026-09-12 移植 CloudBookDownloadActivity] 释放 _prevFb 与 TLS 握手严格错开的协调字段:
  uint32_t enterMs_ = 0;                    // onEnter 首帧上屏时刻, 释放延时基准
  bool pendingStartFetch_ = false;          // 首帧后待起查询(loop 在 _prevFb 释放后提交 fetchTrampoline)
  bool pendingStartDownload_ = false;       // 进入 DOWNLOADING 后待起下载(loop 在 _prevFb 释放后提交 downloadTrampoline)
  bool pendingStartApply_ = false;          // 进入 APPLYING 后待起刷写(loop 在 _prevFb 释放后提交 applyTrampoline)
  std::atomic<uint32_t> renderDoneSeq_{0};  // render() 完成计数(displayBuffer 返回后+1)
  uint32_t redrawReqSeq_ = 0;               // 最近绘制请求时的 renderDoneSeq_ 快照(超过它=该次渲染已完成)

  // [2026-09-05] "Updating..." 过渡态(PREPARING)的两个控制字段:
  //   pendingApply_ —— 过渡结束后该走哪条路: true=刷写 OTA(startApply), false=下载(startDownload)。
  //   prepareStartMs_ —— 进入过渡态的时刻(loop 用 millis() 差值判定是否已停留够久)。
  //   停留够久(保证提示已刷上屏)后由 loop() 启动实际动作, 期间按键一律忽略, 防连按重复提交 worker。
  bool pendingApply_ = false;
  unsigned long prepareStartMs_ = 0;

  // [2026-09-05] RETRY 态的失败来源标记: true=下载阶段失败(DOWNLOADING→RETRY),
  //   false=查询阶段失败(接口访问/解析)。决定 RETRY 的标题文案("Download failed." vs
  //   "Update check failed.")与 Confirm 行为(重新下载 vs 重新查询)。
  bool failIsDownload_ = false;

  // ── 后台 worker(静态, 不持有 this) ──────────────────────────────────────────
  // 【作用】查询 worker: 在 TLS 安全的 pthread 上下文调 ReaderApi::getUpdateInfo 并解析;
  //         先确保 Wi-Fi 已连(未连则 connectSavedWifiBlocking), 再请求; 完成后锁内写结论并置 ready。
  // 【入参】arg — std::shared_ptr<UpdateCtx>*(堆上), worker 取得后持有共享所有权直到返回。
  // 【返回值】nullptr。
  static void* fetchTrampoline(void* arg);

  // 【作用】下载 worker: 确保 Wi-Fi 已连后 HttpDownloader::downloadToFile(url, dest, progress, cancel)
  //         下载固件; 进度经原子字段回报; 完成/失败置对应原子标记。
  // 【入参】arg — std::shared_ptr<UpdateCtx>*(堆上)。
  // 【返回值】nullptr。
  static void* downloadTrampoline(void* arg);

  // 【作用】刷写 worker: 在 pthread 里调 OtaUpdater::installFromFile, 把已下载到 SD 的固件.bin
  //         经标准 esp_ota_write 流程写入下一个 OTA app 分区; 进度经 applyPct 回报, 完成/失败置 applyDone/applyFailed。
  //         (刷写属较重同步操作, 必须跑在 pthread 而非 loopTask, 否则阻塞 >5s 触发 TWDT 复位。)
  // 【入参】arg — std::shared_ptr<UpdateCtx>*(堆上)。
  // 【返回值】nullptr。
  static void* applyTrampoline(void* arg);

  // 【作用】发起刷写: 复位刷写原子标记, 提交 applyTrampoline 到 TaskWorker; 状态切 APPLYING。
  // 【入参】无。【返回值】无。
  void startApply();

  // ── UI 线程侧 ──────────────────────────────────────────────────────────────
  // 【作用】发起一次更新查询: 主线程解析 Wi-Fi 凭据拷入 ctx, 复位结论字段, 提交 fetchTrampoline 到 TaskWorker。
  //         队列满则退回失败兜底(置 fetchFailed+ready, 由 UI 显示 Retry)。
  // 【入参】无。【返回值】无。
  void startFetch();

  // 【作用】发起下载: 复位下载原子标记, 提交 downloadTrampoline 到 TaskWorker; 状态切 DOWNLOADING。
  // 【入参】无。【返回值】无。
  void startDownload();

  // 【作用】进入 "Updating..." 过渡态(PREPARING): 先把提示刷上屏, 停留 kPrepareHoldMs 后才启动实际动作。
  //         [2026-09-05] 用户反馈点 Confirm 后屏幕久无反应、像卡死 —— 真因是下载/刷写的准备阶段
  //         (射频常开确认 + DNS 预热 + TLS 握手)可能耗时数秒且期间零 UI 反馈。本函数先切状态并
  //         requestUpdate() 让 e-ink 刷出 "Updating...", 由 loop() 到点后调 startDownload/startApply。
  // 【入参】apply —— true=过渡结束后刷写 OTA(startApply); false=下载固件(startDownload)。
  // 【返回值】无。
  void beginPrepare(bool apply);

  // 【作用】loop() 中调用: 若查询 worker 已完成且未被取消, 按结论切换 state_(HAS_UPDATE/LATEST/RETRY)。
  //         全程在锁内读 ctx 字段; 切换后 requestUpdate()。
  // 【入参】无。【返回值】bool —— true=本帧已采纳结果并切状态(调用方无需再处理)。
  bool adoptResult();

  // ── 渲染辅助 ────────────────────────────────────────────────────────────────
  // [2026-12-03 UI v8·路线 A] stripHtml() 已随 message 字段一并移除: 服务端动态中文不再
  //   解析/渲染, 无去标签需求。

  // 【作用】把一段文本按词换行(超长单词硬断), 适配 maxW 居中显示。
  //   [2026-09-05] 新增 style 参数: 原实现固定按 REGULAR 量宽, 对 BOLD 标题会低估字宽
  //   (BOLD 比 REGULAR 宽 ~5-10%) → 换行后仍可能超宽被裁。传入实际绘制样式即可精确量宽。
  // 【入参】text —— 原文; maxW —— 最大像素宽; fontId —— 字体 id; style —— 实际绘制字重(量宽用)。
  // 【返回值】std::vector<std::string> —— 逐行文本(已按词断好, 不含换行符)。
  std::vector<std::string> wrapText(const std::string& text, int maxW, int fontId,
                                    EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;

  // [2026-12-02 UI v6] HAS_UPDATE 态版本行: 无框居中一行 "v1.0.0 → (黑胶囊)v1.1.0"。
  //   版本号全 ASCII → 走 Flash 16pt Bold(NOTOSANS_16 槽), 不装任何 SD 实例(零堆开销);
  //   箭头为几何线段+实心三角(不再用 ">" 字形); 新版本黑底反白胶囊。
  //   [2026-12-03 UI v8e] 四态(HAS_UPDATE/DOWNLOADING/DOWNLOAD_DONE/APPLYING)统一走本行
  //   (经 drawUpdatePageBody), 不再分流旧 drawVersionCard。
  // 【入参】centerX —— 屏幕水平中心 x; topY —— 行盒顶部 y。
  // 【返回值】int —— 行盒底部 y。
  int drawVersionRow(int centerX, int topY) const;

  // [2026-12-03 UI v8·路线 A] HAS_UPDATE 态"更新信息"卡片: 三行 标签+值(发布日期/固件文件/
  //   下载版本)。值全部为 ASCII/数字或固定 tr() 文案 —— 标签进 yaml 后自动烘进 flash 字集,
  //   零缺字; 服务端动态中文不渲染。高度固定 3 行。
  // 【入参】centerX —— 屏幕水平中心 x; topY —— 卡片顶部 y; maxW —— 卡片外宽(调用方按屏宽钳制)。
  // 【返回值】int —— 卡片底部 y(供调用方在其下继续绘制须知卡片)。
  int drawUpdateInfoCard(int centerX, int topY, int maxW) const;

  // [2026-12-03 UI v8·路线 A] HAS_UPDATE 态"更新须知"卡片: 三条固定 tr() 文案(电源/耗时勿
  //   关机/自动重启), 圆点列表。文案进 yaml = flash 字集自动覆盖, 零缺字。高度固定 3 行。
  // 【入参】centerX —— 屏幕水平中心 x; topY —— 卡片顶部 y; maxW —— 卡片外宽(调用方按屏宽钳制)。
  // 【返回值】int —— 卡片底部 y。
  int drawNotesCard(int centerX, int topY, int maxW) const;

  // [2026-12-03 UI v8e] HAS_UPDATE/DOWNLOADING/DOWNLOAD_DONE/APPLYING 四态共用页面骨架:
  //   "发现新版本"标题 + 版本胶囊行 + 更新信息卡 + 更新须知卡(确认界面即下载界面, 不跳画面)。
  // 【入参】centerX —— 屏幕水平中心 x; bodyTop —— 内容区顶部 y;
  //         gap —— 两卡纵向间距(竖屏 18 / 屏矮压到 10, 用户指令"空间不够把前面间距调细")。
  // 【返回值】int —— 须知卡底部 y(供调用方判断剩余空间)。
  int drawUpdatePageBody(int centerX, int bodyTop, int gap) const;

  // [2026-12-03 UI v8e] 下载/刷写进行中的底部进度块(替换旧 5 档分段条): 状态标签居中在条
  //   上方, 条与百分比同一行(条左对齐卡片左缘, 百分比固定右侧独立区); 锚定按键提示条上方。
  // 【入参】centerX —— 屏幕水平中心 x; hintsTop —— 按键提示条顶部 y;
  //         pct —— 屏显百分比(loop 节流后的步进值 lastStage_*10, 非实时);
  //         label —— 状态词(下载中/刷写中, i18n); cardW —— 与上方卡片对齐的总宽。
  void drawProgressBlock(int centerX, int hintsTop, int pct, const char* label, int cardW) const;

  // [2026-11-10 移除] wifiStatusLine()(顶部 "Connected: <SSID>" / "Not Connected" 状态行)
  //   已随用户指令取消, 函数与声明一并删除(顶部不再展示 Wi-Fi 连接状态)。

  // 【作用】判断当前 Wi-Fi 是否已连网(连上且拿到有效 IP), 作为"是否可触发查询"的判据。
  // 【入参】无。【返回值】bool —— true=已连网(可发起查询)。
  bool isNetworkReady() const;
};
