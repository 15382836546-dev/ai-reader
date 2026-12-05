#pragma once

#include <functional>
#include <memory>
#include <mutex>  // std::mutex / std::lock_guard: WebConnectCtx 结果锁(主线程/worker 并发读写保护)
#include <string>

#include "NetworkModeSelectionActivity.h"
#include "activities/Activity.h"
#include "network/CrossPointWebServer.h"
#include "SilentRestart.h"  // [导航记录 2026-09-22 解耦] kNav* 路径常量 + recordNavigation(): 返回目标由调用方经构造参数传入

// Web server activity states
enum class WebServerActivityState {
  MODE_SELECTION,  // Choosing between Join Network and Create Hotspot
  WIFI_SELECTION,  // WiFi selection subactivity is active (for Join Network mode)
  AP_STARTING,     // Starting Access Point mode
  SERVER_RUNNING,  // Web server is running and handling requests
  SHUTTING_DOWN,   // Shutting down server and WiFi
  WIFI_CONNECT_FAILED,  // [2026-09-10] 自动连网: 有凭据但连网失败; 显示 "Wi-Fi connection failed" + 确认键 Retry 可重试
  WIFI_NO_CONFIG        // [2026-09-10] 自动连网: 无已存 Wi-Fi 配置; 显示 "configure first then return", 无确认键, 不跳 Wi-Fi 连接界面
};

/**
 * CrossPointWebServerActivity is the entry point for file transfer functionality.
 * It:
 * - First presents a choice between "Join a Network" (STA), "Connect to Calibre", and "Create Hotspot" (AP)
 * - For STA mode: Launches WifiSelectionActivity to connect to an existing network
 * - For AP mode: Creates an Access Point that clients can connect to
 * - Starts the CrossPointWebServer when connected
 * - Handles client requests in its loop() function
 * - Cleans up the server and shuts down WiFi on exit
 */
class CrossPointWebServerActivity final : public Activity {
  WebServerActivityState state = WebServerActivityState::MODE_SELECTION;

  // [2026-11-09 已撤销] 原 lastRenderedState_ 状态切换 GC 方案(render() arm forceFullClearNext)
  //   实机验证 GC 闪屏呈乱码状且违背"EPUB 式无闪"预期, 已整体删除。真根因(5s 空闲断屏
  //   RST 唤醒清掉 0x10 黑基准)由 FreeInkDisplay 黑基分支重建 + main.cpp screenPowerOff
  //   门控修复, 本页推屏保持 EPUB 同款 DU 差分。

  // Network mode
  NetworkMode networkMode = NetworkMode::JOIN_NETWORK;
  bool isApMode = false;

  // Web server - owned by this activity
  std::unique_ptr<CrossPointWebServer> webServer;

  // Server status
  std::string connectedIP;
  std::string connectedSSID;  // For STA mode: network name, For AP mode: AP name

  // Performance monitoring
  unsigned long lastHandleClientTime = 0;

  // Sustained WiFi-loss tracking; abandon only after WIFI_ABANDON_MS.
  int consecutiveDisconnects = 0;
  unsigned long firstDisconnectAt = 0;
  static constexpr unsigned long WIFI_ABANDON_MS = 5UL * 60UL * 1000UL;

  // Cached signal-strength bracket (0..4) for the WiFi indicator.
  int lastWifiBars = 0;

  // 由 CMD:WEB 置 true: onEnter 跳过"网络模式选择"界面, 直接读已存 Wi-Fi 自动连网起 Web 服务
  bool autoConnectWifi = false;

  // [2026-09-04] 从设置列表 → Transfer Methods → "Computer Transfer" 进入时置 true:
  //   STA 模式头部从通用 "File Transfer" 改为 "Computer Transfer", 区分与"File Transfer"的入口。
  //   仅影响 STA 模式头部; AP 模式头部仍走 isApMode 分支(见 renderServerRunning)。
  //   不置 true 时(原入口: NetworkModeSelectionActivity 直接进入 / CMD:WEB / OtherTransferActivity Confirm)
  //   行为完全不变。
  bool computerTransferEntry = false;

  // [2026-09-04] 从设置列表 → Transfer Methods → "Other Transfer Methods" 进入时置 true:
  //   onEnter 跳过 NetworkModeSelectionActivity 直接进入 AP_STARTING, 并以"hotspot info"布局渲染
  //   (突出 SSID + 密码 + URL, 弱化原 WiFi QR + URL QR 双码块)。AP 模式头部从通用
  //   "Hotspot Mode" 改为 "Hotspot Transfer"。
  //   不置 true 时(原入口: NetworkModeSelectionActivity 选 CREATE_HOTSPOT / OtherTransferActivity Confirm)
  //   行为完全不变。
  bool startAsHotspot = false;

  // [导航记录 2026-09-22 解耦] 由构造参数传入的"返回目标": 跳转本页时调用方(设置列表)记录其自身页面与
  //   列表索引, 供 onExit 触发静默重启时据此恢复到上一个页面(而非硬耦合/写死回主页)。onEnter 记
  //   kNavComputerTransfer(页内低堆重启重进本页), onExit 记 returnNavPath_/returnListIndex_(退出驱动重启回上一页)。
  //   本类不关心"上一个页面叫什么", 只负责回放调用方给的值 —— 与具体父页解耦。
  const char* returnNavPath_ = kNavHome;  // 默认回主页(CMD:WEB / 路由恢复等无明确父页场景)
  int32_t returnListIndex_ = 0;           // 默认定位首项(listIndex 默认 0)

  void renderServerRunning() const;
  void renderWifiIndicator(int subHeaderTop) const;
  // [2026-09-10] Wi-Fi 自动连网失败的两类状态渲染: 失败态(确认键 Retry 可重试) / 无配置态(无确认键, 不跳 Wi-Fi 连接界面)。
  //   非 const: 内部需调 renderer.displayBuffer()(非 const 方法) 推屏。
  void renderWifiError();
  // [2026-09-04] 集中三入口标记 (isApMode / computerTransferEntry / startAsHotspot) 决定头部标题:
  //   AP + startAsHotspot → "Hotspot Transfer"; AP + 其他 → "Hotspot Mode";
  //   STA + computerTransferEntry → "Computer Transfer"; STA + 其他 → "File Transfer"。
  const char* renderHeaderText_() const;
  // [2026-09-04] 设置→Transfer Methods→Other Transfer Methods 进入时的 AP 内容渲染:
  //   突出 SSID + 密码 + URL, 一张 WiFi 配置 QR(扫码即可自动连入热点), 弱化原"双 QR 大块"。
  void renderHotspotTransferRunning() const;

  void onNetworkModeSelected(NetworkMode mode);
  void onWifiSelectionComplete(bool connected);
  void startAccessPoint();
  void startWebServer();
  // 【CMD:WEB 专用】[2026-10-09 改为对齐 Phone Transfer 后台连网] 主线程解析已存 Wi-Fi 凭据,
  //        有凭据则提交 TaskWorker 后台 pthread 跑阻塞连网(不冻主线程/不丢 log), 无凭据进 WIFI_NO_CONFIG;
  //        连网结果由 loop() 的 harvestWifiConnect() 收割(成功→起 Web, 失败→WIFI_CONNECT_FAILED Retry)。
  //        不再于主线程直接调 connectSavedWifiBlocking("WEBACT",20000) 阻塞 20s(旧实现会冻主线程、导致无 log)。
  void connectStoredWifiAndStartServer();

  // [2026-10-09 对齐 Phone Transfer] 后台 pthread 连网与 UI 线程共享的结果上下文:
  //   凭据由主线程在 connectStoredWifiAndStartServer() 解析好拷入 ssid/password, worker 只读、不碰 SD/NVS。
  //   ready 置 true 表示 worker 已完成(成功或失败), 由 loop() 的 harvestWifiConnect() 收割并切换状态。
  struct WebConnectCtx {
    std::mutex mtx;
    bool ready = false;         // worker 是否已完成(成功或失败都置 true)
    bool cancelled = false;     // Activity 退出后置 true, worker 丢弃结果不访问已销毁界面
    bool connected = false;     // 连上且拿到非 0 IP
    bool connectFailed = false; // 连不上(AP不可达/认证失败/超时)
    std::string ssid;           // 主线程解析好的明文 SSID(worker 只读)
    std::string password;       // 主线程解析好的明文密码(worker 只读)
    std::string ip;             // 成功后回填: 实际拿到的 IP
    std::string ssidOut;        // 成功后回填: 实际连上的 SSID
    int rssi = 0;               // 成功后回填: 信号强度(dBm)
  };

  // [2026-10-09 对齐 Phone Transfer] 主线程与后台连接 worker 共享的结果上下文(keep-alive 期间可被 onExit 置 cancelled)。
  std::shared_ptr<WebConnectCtx> connectCtx_;

  // ── 后台连接 worker(由 TaskWorker 调用) ────────────────────────────────
  // 【作用】在常驻 pthread 里跑 connectSavedWifiBlocking(ssid,password,"WEBACT",20000) 阻塞连网;
  //        成功后回填 IP/SSID/RSSI, 失败则置 connectFailed 并延迟关射频; 全程不引用 this, Activity 销毁也安全。
  // 【入参】arg — std::shared_ptr<WebConnectCtx>*(堆上); 函数取得后持有共享所有权直到返回。
  // 【返回值】nullptr。
  static void* connectTrampoline(void* arg);

  // ── 结果收割(主线程, 由 loop() 调用) ──────────────────────────────────
  // 【作用】检测 connectCtx_->ready, 据 connected/connectFailed 切状态: 成功→onWifiSelectionComplete(true) 起 Web;
  //        失败→WIFI_CONNECT_FAILED(Retry 可重试)。替代原"主线程直接阻塞 connectSavedWifiBlocking"。
  // 【入参】无(读 connectCtx_)。【返回值】无(状态切换经 requestUpdate())。
  void harvestWifiConnect();

  // [2026-09-18 修复] _prevFb(52KB 差分基准帧)的释放时机改为「首帧渲染之后」:
  //   进入(onEnter)不再立即 setBaselessMode(true), 而是先渲染首帧(仍用 _prevFb 做差分基准,
  //   从上一屏平滑差分过渡、不闪), 记 enterMs_ 为首帧上屏时刻; loop() 中延时 kReleasePrevFbDelayMs
  //   后才 releasePrevFrameBuffer()/setBaselessMode(true)(进入全刷模式), 并随之触发 web 链接
  //   (startAccessPoint()/connectStoredWifiAndStartServer()) —— 即"释放 _prevFb 之后再起 Web 服务",
  //   保证 WebServer/lwIP 拿到 52KB 堆。退出(onExit)调 setBaselessMode(false)+forceFullClearNext() 恢复。
  //   旧的 prevFbReleased_ / releasePrevFrameBufferForWeb_ / fragBuffer_ 已于 [2026-09-15] 移除。
  unsigned long serverRunningSinceMs_ = 0;

  // [2026-09-18 修复] 首帧后释放 _prevFb 的时序控制(参考 CloudBookDownloadActivity 的范式, 但不空等):
  //   enterMs_          —— 首帧上屏时刻(millis()); render() 首次画出自家帧后置 0→赋值, 仅置一次。
  //   prevFbReleased_   —— _prevFb 是否已释放(进入 baseless 全刷); startWebServer() 也会兜底释放。
  //   pendingStartWeb_  —— 直接入口(autoConnectWifi / startAsHotspot)是否在释放后才起 Web 服务。
  //   kReleasePrevFbDelayMs —— 首帧上屏到释放的【额外】延时(毫秒); 默认 0 = 首帧上屏即释放, 不空等,
  //                          以免拖慢"电脑传书"启动(连网本身是主要耗时, 不应再额外空等)。
  unsigned long enterMs_ = 0;
  bool prevFbReleased_ = false;
  bool pendingStartWeb_ = false;
  static constexpr unsigned long kReleasePrevFbDelayMs = 0;

  // [2026-11-06 移除白闪守卫] 原 2026-10-30 方案B: 静置每 kIdleGhostGuardMs(2min) 强制 LUT_SOFT
  //   白闪清物理残影 —— 内容不变也刷新, 用户指令移除("界面不变化就不要刷新界面")。完整设计注释见
  //   git 历史(本文件 kIdleGhostGuardMs/lastGhostGuardMs_); 需要恢复时连同 loop() 守卫块一起找回。

  // [2026-09-04 任务3] 屏底上传状态("Uploading <filename>" / "Upload complete")的增量重绘追踪。
  //   轮询 getWsUploadStatus() 仅在状态变化时 requestUpdate(), 避免 e-ink 每帧全刷;
  //   uploadWasInProgress_ 记录上一轮是否在传, uploadLastCompleteAt_ 记录上一轮完成时间戳(据此检测新完成)。
  bool uploadWasInProgress_ = false;
  unsigned long uploadLastCompleteAt_ = 0;

 public:
  // 【作用】构造 CrossPointWebServerActivity 实例, 透传 renderer/mappedInput 给基类。
  //   autoConnectWifi        —— 见成员注释; CMD:WEB / 其他"自动连网起服务"入口置 true。
  //   computerTransferEntry  —— 见成员注释; 设置→Transfer Methods→Computer Transfer 入口置 true
  //                             (STA 模式头部改 "Computer Transfer")。
  //   startAsHotspot         —— 见成员注释; 设置→Transfer Methods→Other Transfer Methods
  //                             入口置 true (跳过 NetworkModeSelectionActivity, 直接 AP_STARTING + 起热点)。
  //   returnNavPath          —— [导航记录 2026-09-22 解耦] 调用方在跳转时传入的"上一个页面"路径常量(如 kNavSettings);
  //                             供本页 onExit 触发静默重启时恢复到该页面, 而非写死回主页。默认 kNavHome。
  //   returnListIndex        —— [导航记录 2026-09-22 解耦] 上述页面恢复时应定位到的列表项索引(0-based);
  //                             供路由块经 goToSettings(idx) 等落到原来那一项。默认 0。
  // 【入参】renderer/mappedInput —— 框架注入的渲染器与输入映射器引用;
  //        autoConnectWifi/computerTransferEntry/startAsHotspot —— 入口行为标记, 默认 false;
  //        returnNavPath/returnListIndex —— 解耦"返回目标", 默认 kNavHome / 0。
  // 【返回值】无(构造函数)。
  // [导航记录 2026-09-22 解耦] returnNavPath / returnListIndex 由【调用方】在跳转时传入"上一个页面 + 其列表选中项",
  //   供 onExit 触发静默重启时恢复到该页面并定位到 listIndex。本类不写死父页, 彻底解耦。
  //   listIndex 默认 0; 无明确父页(CMD:WEB / 路由恢复)时父页默认 kNavHome。
  explicit CrossPointWebServerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                       bool autoConnectWifi = false, bool computerTransferEntry = false,
                                       bool startAsHotspot = false,
                                       const char* returnNavPath = kNavHome, int32_t returnListIndex = 0)
      : Activity("CrossPointWebServer", renderer, mappedInput), autoConnectWifi(autoConnectWifi),
        computerTransferEntry(computerTransferEntry), startAsHotspot(startAsHotspot),
        returnNavPath_(returnNavPath), returnListIndex_(returnListIndex) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool skipLoopDelay() override { return webServer && webServer->isRunning(); }
  bool preventAutoSleep() override { return webServer && webServer->isRunning(); }
};
