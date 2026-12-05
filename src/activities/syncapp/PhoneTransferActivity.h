#pragma once

// ===========================================================================
// PhoneTransferActivity.h — "Phone Transfer" (Sync/App → Phone Transfer)
// ---------------------------------------------------------------------------
// 【文件作用】
//   SyncApp 二级菜单 "Phone Transfer" 行的目标 Activity。参考用户截图布局:
//     - 顶部: 当前 Wi-Fi 连接状态(SSID + 信号条); 未配置时提示 "Please configure Wi-Fi first"
//     - 中部: 编号步骤文案(英文, 取自截图但改为手机扫码指引)
//     - 注意事项(Note) 区: 3 条使用须知
//     - 底部大块 QR code: 载荷 = 设备 HTTP URL(http://<IP>/), 手机扫码直接打开 Web 文件管理
//   功能与 CrossPointWebServerActivity 一致: 启动 CrossPointWebServer(WebDAV + /files +
//   /download), 让手机浏览器访问设备。区别在于本 Activity 是"手机扫码"专用入口,
//   UI 布局以二维码为中心, 不提供 AP/STA 模式选择(复用已有 Wi-Fi 连接)。
//
// 【Wi-Fi 连接逻辑(参考 PhonePushActivity::startCloudListLoad 的"最近一次 Wi-Fi"流程)】
//   进入本界面后:
//     1. 主线程 WIFI_STORE.load() 走 NVS(安全), 取 lastSsid = getLastConnectedSsid();
//        优先 findCredential(lastSsid), 退化取 getCredentials().front() —— 解析出明文凭据。
//     2. 若当前已 WL_CONNECTED(别的界面已拉起射频) → 直接复用当前连接, 不重连。
//     3. 无可用凭据(无 lastSsid 且无任何已存网络) → 状态切 ConfigureWifi, 提示"请先配置 Wi-Fi"。
//     4. 有凭据但未连 → 交 TaskWorker 后台 pthread 跑 connectSavedWifiBlocking(阻塞版, 不冻主线程/
//        不触发 TWDT); 成功回填 IP/SSID/RSSI 切 Connected, 失败切 ConnectFailed 提示"Wi-Fi连接失败"。
//
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <memory>       → std::unique_ptr<CrossPointWebServer>(Web 服务实例所有权);
//                     std::shared_ptr<TransferCtx>(主线程/worker 共享结果上下文)。
//   <string>       → std::string(Wi-Fi SSID/IP/URL 拼接存储)。
//   <mutex>        → std::mutex(TransferCtx 结果锁, 主线程/worker 并发读写保护)。
//   "Activity.h"   → Activity 基类: onEnter/onExit/loop/render(RenderLock&&) 等虚函数;
//                     renderer/mappedInput 引用; requestUpdate()/finish()。
//   "network/CrossPointWebServer.h"
//                  → CrossPointWebServer 类: begin()/isRunning()/handleClient()
//                     (HTTP/WebSocket/WebDAV 文件服务)。
//   "WifiCredentialStore.h"
//                  → WIFI_STORE 宏(WifiCredentialStore::getInstance()): load()/getCredentials()/
//                     getLastConnectedSsid()/findCredential(); WifiCredential{ssid,password}。
// ===========================================================================

#include <memory>
#include <mutex>
#include <string>

#include "activities/Activity.h"
#include "network/CrossPointWebServer.h"
#include "WifiCredentialStore.h"  // WIFI_STORE 宏 + WifiCredential::getInstance()/getLastConnectedSsid()/findCredential()/getCredentials()
#include "SilentRestart.h"  // [导航记录 2026-09-22] kNav* 路径常量 + recordNavigation(): 返回目标由调用方经构造参数传入(与 VRCode/CrossPointWebServerActivity 同款)

class PhoneTransferActivity final : public Activity {
 public:
  // 状态机: 配置Wi-Fi提示 / 连接中 / 已连接(出QR) / 连接失败提示
  enum class State { ConfigureWifi, Connecting, Connected, ConnectFailed };

 private:
  // 后台连接 worker 与 UI 线程共享的结果上下文(仿 PhonePushActivity::CloudLoadCtx):
  //   凭据已由主线程在 onEnter 解析好拷入 ssid/password, worker 只读、不碰 SD/NVS。
  struct TransferCtx {
    std::mutex mtx;
    bool ready = false;         // worker 是否已完成(成功或失败都置 true)
    bool cancelled = false;     // Activity 退出后置 true, worker 丢弃结果不访问已销毁界面
    bool hasCred = false;       // 主线程是否解析到可用凭据
    bool connected = false;     // 连上且拿到非 0 IP
    bool connectFailed = false; // 连不上(AP不可达/认证失败/超时)
    std::string ssid;           // 主线程解析好的明文 SSID(worker 只读)
    std::string password;       // 主线程解析好的明文密码(worker 只读)
    std::string ip;             // 成功后回填: 实际拿到的 IP
    std::string ssidOut;        // 成功后回填: 实际连上的 SSID
    int rssi = 0;               // 成功后回填: 信号强度(dBm)
  };

  // Web server instance (owned; same as CrossPointWebServerActivity pattern)
  std::unique_ptr<CrossPointWebServer> webServer_;

  // 主线程与后台连接 worker 共享的结果上下文(keep-alive 期间可被 onExit 置 cancelled)
  std::shared_ptr<TransferCtx> ctx_;

  // 当前连接状态(单一事实来源)
  State state_ = State::ConfigureWifi;

  // 已连状态下的展示信息(Connected 分支渲染用)
  std::string connectedIP_;
  std::string connectedSSID_;
  int lastWifiBars_ = 0;  // Wi-Fi 信号条(0..4), 用于指示渲染
  int wifiBarsCandidate_ = -1;  // [2026-09-15] RSSI 去抖候选值: 新 bars 连续 2 次健康检查一致才提交, 防边界抖动导致周期性全刷

  // [2026-09-15 优化] _prevFb 的释放改由 FreeInkDisplay::setBaselessMode(true)(onEnter 调用)
  //   统一处理: 进入即释放 52KB 并进入全刷模式, 退出(onExit)调 setBaselessMode(false) 恢复。
  //   不再需要 per-activity 的 prevFbReleased_ 标志与延迟/ping-pong 释放逻辑。
  unsigned long serverRunningSinceMs_ = 0;

  // [导航记录 2026-09-22] 返回目标: 由调用方在跳转时传入"上一个页面"路径常量(如 kNavSettings)与列表选中项,
  //   供本页 onExit 触发静默重启时恢复到该页面, 而非写死回主页。默认 kNavHome(SyncApp 入口等无明确父页场景)。
  const char* returnNavPath_ = kNavHome;
  int returnListIndex_ = -1;

  // [2026-09-04 任务3] 屏底上传状态("Uploading <filename>" / "Upload complete")的增量重绘追踪。
  //   轮询 getWsUploadStatus() 仅在状态变化时 requestUpdate(), 避免 e-ink 每帧全刷;
  //   uploadWasInProgress_ 记录上一轮是否在传, uploadLastCompleteAt_ 记录上一轮完成时间戳(据此检测新完成)。
  bool uploadWasInProgress_ = false;
  unsigned long uploadLastCompleteAt_ = 0;

  // ── 后台连接 worker(由 TaskWorker 调用) ────────────────────────────────
  // 【作用】在常驻 pthread 里跑 connectSavedWifiBlocking 阻塞连网; 成功后回填 IP/SSID/RSSI,
  //        失败则置 connectFailed 并延迟关射频; 全程不引用 this, Activity 销毁也安全。
  // 【入参】arg — std::shared_ptr<TransferCtx>*(堆上); 函数取得后持有共享所有权直到返回。
  // 【返回值】nullptr。
  static void* connectTrampoline(void* arg);

  // ── 生命周期 / 渲染 ───────────────────────────────────────────────────
  void startWebServer();
  // [2026-10-09] 从 onEnter() 抽出的「解析凭据 → 复用当前连接/起后台连接/提示配置」流程。
  //   作用: 供 onEnter() 与"失败后点确认键重试"共用, 使连网失败不必只能 Back 退出重进。
  //   入参: 无(读成员 ctx_ 与 WIFI_STORE)。返回值: 无(结果经 ctx_ 回填, 由 loop() 收割)。
  void startConnect();
  void renderWithWifi() const;
  // confirmLabel: 确认键文案(默认空=不显示)。ConnectFailed 传 tr(STR_RETRY) 以支持原地重试。
  void renderPrompt(const char* line1, const char* line2, const char* confirmLabel = "") const;  // ConfigureWifi / ConnectFailed 共用
  void renderConnecting() const;
  void renderWifiIndicator(int subHeaderTop) const;

  // 【作用】主线程解析"最近一次 Wi-Fi"凭据(仿 PhonePushActivity::startCloudListLoad):
  //        WIFI_STORE.load()(NVS 安全) → lastSsid=getLastConnectedSsid() →
  //        优先 findCredential(lastSsid), 退化 getCredentials().front()。
  //        返回可用凭据指针(无则 nullptr)。仅读、不碰 SD。
  // 【入参】无。【返回值】const WifiCredential* —— 可用凭据; 无则返回 nullptr。
  const WifiCredential* resolveLastCredential();

 public:
  // 【作用】构造 PhoneTransferActivity 实例, 透传 renderer/mappedInput 给基类。
  // 【入参】renderer/mappedInput —— 框架注入的渲染器与输入映射器引用。
  //        returnNavPath / returnListIndex —— [导航记录 2026-09-22] 调用方在跳转时传入的"上一个页面"路径常量
  //          (如 kNavSettings)与列表选中项索引; 供本页 onExit 触发静默重启时恢复到该页面, 而非写死回主页。
  //          无明确父页(CMD:PHONE / 路由恢复)时默认 kNavHome / -1。
  // 【返回值】无(构造函数)。
  explicit PhoneTransferActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                 const char* returnNavPath = kNavHome, int returnListIndex = -1)
      : Activity("PhoneTransfer", renderer, mappedInput),
        returnNavPath_(returnNavPath), returnListIndex_(returnListIndex) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool skipLoopDelay() override { return webServer_ && webServer_->isRunning(); }
  bool preventAutoSleep() override { return webServer_ && webServer_->isRunning(); }
};
