// ===========================================================================
// PhoneTransferActivity.cpp — "Phone Transfer" 实现
// ---------------------------------------------------------------------------
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <GfxRenderer.h>            → GfxRenderer 渲染器: clearScreen / drawText /
//                                 drawCenteredText / fillRect / drawRect /
//                                 drawLine / getTextWidth / getLineHeight /
//                                 getScreenWidth / getScreenHeight /
//                                 displayBuffer / Color 枚举(White/Black)。
//   <WiFi.h>                   → WiFi 类: status() / SSID() / localIP() /
//                                 RSSI() / WL_CONNECTED / wl_status_t。
//   <algorithm>                → std::clamp (barsForRssi 信号条换算)。
//   <cstdio>                   → snprintf(IP 地址格式化)。
//   <mutex>                    → std::mutex / std::lock_guard(TransferCtx 结果锁)。
//   <I18n.h>                   → tr(STR_BACK) / tr(STR_EXIT) 等 StrId 宏。
//   "WifiCredentialStore.h"    → WIFI_STORE 宏 + WifiCredential{ssid,password}:
//                                 load()/getLastConnectedSsid()/findCredential()/getCredentials()。
//   "network/WifiReconnect.h"  → connectSavedWifiBlocking(ssid,password,tag,ms) 后台线程阻塞连网(扫描先行+轮询);
//                                 wifiRequestActive() 持有射频; wifiScheduleDeferredOff(ms) 延迟关射频。
//   "network/TaskWorker.h"     → TaskWorker::instance().submit(fn) 把阻塞连网交常驻 pthread(绝不用 xTaskCreate)。
//   "MappedInputManager.h"     → wasPressed(Button::Back); mapLabels(...)。
//   "components/UITheme.h"     → UITheme::getInstance(): getMetrics() 拿 ThemeMetrics;
//                                 GUI = UITheme::getInstance().getTheme(), 暴露 drawHeader / drawSubHeader / drawButtonHints。
//   "fontIds.h"                → UI_12_FONT_ID / UI_12_FONT_ID / UI_12_FONT_ID。
//   "network/CrossPointWebServer.h"
//                              → CrossPointWebServer: begin()/isRunning()/handleClient()。
//   "util/QrUtils.h"           → QrUtils::drawQrCode(renderer, bounds, payload)
//                                 —— 在指定矩形内渲染 QR 码(payload=URL 字符串)。
//   "util/TaskWatchdog.h"      → resetTaskWatchdogIfSubscribed()
//                                 —— TWDT 喂狗(与 WebServerActivity 同款防护)。
// ===========================================================================

#include "PhoneTransferActivity.h"

#include <GfxRenderer.h>
#include <HalDisplay.h>  // 全局 display 对象: releasePrevFrameBuffer()/ensurePrevFrameBuffer()/forceFullClearNext()
#include "SilentRestart.h"  // silentRestart()/transferRestartBudgetReset(): 软重启整理堆碎片 / 服务启动成功清传书重启预算
#include "NvsStore.h"       // NvsStore::instance().setReopenFile(3,""): 低堆重启前写 type=3, 供重启后重进本页
#include "SdCardFontSystem.h"  // 全局 sdFontSystem: suppressForUiOnlyPage() 卸载 SD 字体+抑制重载
#include <I18n.h>
#include <WiFi.h>
#include <algorithm>   // std::clamp (barsForRssi)
#include <cstdio>
#include <mutex>
#include <new>          // std::nothrow (startWebServer 用 new(std::nothrow) 判空而非捕获异常)

#include "MappedInputManager.h"
#include "WifiCredentialStore.h"     // WIFI_STORE 宏 + WifiCredential
#include "components/UITheme.h"
#include "fontIds.h"
#include "I18nKeys.h"
#include "network/CrossPointWebServer.h"
#include "network/TaskWorker.h"      // TaskWorker::instance().submit (常驻 pthread)
#include "network/WifiReconnect.h"   // connectSavedWifiBlocking / wifiRequestActive / wifiScheduleDeferredOff
#include "util/QrUtils.h"
#include "util/TaskWatchdog.h"

namespace {

// Wi-Fi 延迟关闭宽限期(与 PhonePushActivity / SystemUpdateActivity 一致: 10 秒)。
// 退出本界面后若用户在宽限期内再次进入, 射频保持开启, 省一次重连。
constexpr unsigned long kWifiDeferMs = 10000;

// STA 模式 WiFi 丢失后放弃等待的时长(与 CrossPointWebServerActivity 的 WIFI_ABANDON_MS 一致: 5 分钟)
constexpr unsigned long WIFI_ABANDON_MS = 5UL * 60UL * 1000UL;

// 0..4 bars from RSSI (dBm), with 3 dBm hysteresis (从 CrossPointWebServerActivity 复制)
int barsForRssi(int rssi, int currentBars) {
  static constexpr int RISE_DBM[] = {-85, -75, -65, -55};
  static constexpr int FALL_DBM[] = {-88, -78, -68, -58};
  int bars = std::clamp(currentBars, 0, 4);
  while (bars < 4 && rssi >= RISE_DBM[bars]) bars++;
  while (bars > 0 && rssi < FALL_DBM[bars - 1]) bars--;
  return bars;
}

}  // namespace

// ===========================================================================
// resolveLastCredential —— 主线程解析"最近一次 Wi-Fi"凭据(仿 PhonePushActivity)
// ---------------------------------------------------------------------------
// 【作用】走 NVS 安全载入凭据, 优先用上次连过的 SSID, 退化取列表第一个。
//        全程只读写内存单例, 不碰 SD 卡, 可在主线程安全调用。
// 【入参】无。【返回值】const WifiCredential* —— 可用凭据指针; 无则返回 nullptr。
// ===========================================================================
const WifiCredential* PhoneTransferActivity::resolveLastCredential() {
  // 作用: WIFI_STORE.load() —— 从 NVS(内部 flash, 不依赖 SD 卡)重新载入已存凭据到内存单例。
  //       必须在主线程做(不在 worker 内), 由本函数解析出 ssid/password 供后续连接使用。
  WIFI_STORE.load();
  // 作用: getLastConnectedSsid() —— 取"上次成功连上的 SSID"(recordConnectionSuccess 写入);
  //       返回 const std::string&。空串表示从未连过或已被清。
  const std::string& lastSsid = WIFI_STORE.getLastConnectedSsid();
  const WifiCredential* cred = nullptr;
  LOG_DBG("PHXFER", "resolveLastCredential lastSsid:'%s'", lastSsid.c_str());
  if (!lastSsid.empty()) {
    // 作用: findCredential(lastSsid) —— 在凭据列表里按 SSID 精确查找; 命中返回指针, 否则 nullptr。
    cred = WIFI_STORE.findCredential(lastSsid);  // 优先用"上次连过的 SSID"
  }
  if (!cred) {
    // 作用: getCredentials() —— 返回 const std::vector<WifiCredential>&(全部已存网络);
    //       退化取第一个(用户可能清过 lastSsid, 但列表仍有可用网络)。
    const auto& all = WIFI_STORE.getCredentials();
    if (!all.empty()) cred = &all.front();  // 退化取凭据列表里第一个
  }
  return cred;
}

// ===========================================================================
// onEnter —— 解析凭据 → 复用/连接/提示, 启动 Web 服务或显示英文提示
// ===========================================================================
void PhoneTransferActivity::onEnter() {
  Activity::onEnter();

  // [2026-09-15 优化] 进入即进入"无基准全刷"模式: 释放 52KB _prevFb(给 WebServer/lwIP 用),
  //   且后续所有刷新走 baseless FULL_REFRESH(全刷), 不再差分 —— 传书页屏幕常断电, 无需差分。
  //   退出时 onExit 调 setBaselessMode(false) 恢复。
  // [2026-11-03] 传书屏(QR/进度)每帧本就是一次 FULL 白刷已清残影, 不需要周期黑刷: 紧跟 setBaselessMode(true)
  //   之后把白刷周期设为 kWhiteFlashPeriodTransfer(极大), 使"每 N 次白刷后第 N+1 次黑刷"在会话内几乎不触发,
  //   消除"画面一会放一会就发黑"的感知(默认 4 → 每 5 次刷新一次 LUT_GC 黑闪)。
  // [2026-11-06 噪点排查·白→黑] 用户要求手机传书页白刷改黑刷: setWhiteFlashPeriod(0) = baseless
  //   每帧都跳过白刷预约 → 走 LUT_GC 黑闪全清(FreeInkDisplay.cpp baseless 分支 ++count>0 恒真)。
  //   对照"传书屏反复白刷"与撤场噪点的相关性; 周期语义见 FreeInkDisplay::setWhiteFlashPeriod。
  display.setBaselessMode(true);
  display.setWhiteFlashPeriod(0);
  // [2026-11-09 黑基准差分·对齐电脑传输] 与 CrossPointWebServerActivity 同款: 控制器 old RAM
  //   (0x10) 建立帧写一次全黑, 此后恒黑不重写; 每帧只写新帧(0x13), DU 差分 → 内容更新只有
  //   变化像素翻转(~410ms), 不再每帧 GC 黑闪。QR 码/进度条黑模块落在物理白像素上由
  //   LUT_DU_BLACKBASE 的 BB 组 14 帧黑驱拉实(浅字修复, Uc8279Driver.cpp 同日注释)。
  //   必须在 setBaselessMode(true) 之后调用(本模式不使用 _prevFb); setWhiteFlashPeriod(0)
  //   保留为退出黑基后的兜底语义(黑基分支不消费白刷周期)。建立帧: 面板已有同画面时走
  //   静默建立(零闪), 内容变化时走一次 GC; 空闲断屏/异常 RST 由 main.cpp 门控 +
  //   FreeInkDisplay _panelResetPending 安全网全局兜底, 与电脑传输完全一致。
  display.setBlackBaseMode(true);

  // [2026-11-24 用户拍板·传书页用内置简体字] 本页不加载 SD 字库, 卸载残留的 SD 字体并把
  //   内存全部归还堆。两条到达路径:
  //     ① 静默重启直达: main.cpp 已不调 catch-up → SD 字体从未加载 → unloadForIdle no-op;
  //     ② 首页/设置正常进入: SD 字体早被 HomeActivity 用 begin() 装成 reader+14+16 多实例
  //        (≈26KB) → 本处全量卸载, largest 回弹到进页前水平。
  //   卸载后本页中文全部走 flash 烘焙简体字(候选①' 整串覆盖), 与 1.3.0 显示一致;
  //   超出 778 字的动态中文(中文 SSID 生僻字)显示豆腐 —— 1.3.0 亦如此, 非回归。
  //   不卸载的后果(两轮实测): 页面渲染中文持续走 SdCardFont 的 glyph 读取路径,
  //   稳态 largest 只剩 16.9KB, Web 服务的 /files 大目录 JSON(20KB 闸门)直接 503。
  //   【持锁】unloadForIdle 会 delete 字体对象 → 必须持 RenderLock。
  //   【抑制】onExit 前 reloadSuppressed_=true, 渲染线程的 CJK miss 钩子不会把字体重载回来。
  {
    RenderLock lock(*this);
    sdFontSystem.suppressForUiOnlyPage(renderer);
  }

  LOG_DBG("PHXFER", "Free heap at onEnter: %d bytes", ESP.getFreeHeap());

  // 1. 解析凭据 → 复用当前连接 / 起后台连接 / 提示先配置 Wi-Fi
  //    (抽成 startConnect(): 连接失败后点确认键"重试"直接复用本流程)
  startConnect();
}

// ===========================================================================
// startConnect —— 解析凭据 → 复用当前连接 / 起后台连接 / 提示先配置 Wi-Fi
// ---------------------------------------------------------------------------
// 【作用】onEnter() 与"连接失败后点确认键重试"共用的连网入口:
//   ① 已连着 Wi-Fi(别的界面拉起的) → 直接复用并起 Web 服务;
//   ② 无可用凭据 → State::ConfigureWifi 提示先配置(此态确认键留空, 重试无意义);
//   ③ 有凭据未连 → 新建 TransferCtx 交 TaskWorker 后台连(不冻主线程)。
// 【入参】无(读 WIFI_STORE 与成员 ctx_)。【返回值】无(结果经 ctx_ 回填, 由 loop() 收割)。
// ===========================================================================
void PhoneTransferActivity::startConnect() {
  // 1. 主线程解析"最近一次 Wi-Fi"凭据(走 NVS 安全)
  const WifiCredential* cred = resolveLastCredential();

  // 2. 已连着 Wi-Fi(别的界面已拉起射频) → 直接复用当前连接, 不重连(避免无谓断流)
  //    作用: WiFi.status() —— 查询当前 Wi-Fi 驱动状态; WL_CONNECTED 表示已关联 AP 且拿到 IP。
  if (WiFi.status() == WL_CONNECTED) {
    connectedIP_ = WiFi.localIP().toString().c_str();
    connectedSSID_ = WiFi.SSID().c_str();
    lastWifiBars_ = barsForRssi(WiFi.RSSI(), 0);
    wifiBarsCandidate_ = -1;  // [2026-09-15] 清掉上次会话残留的去抖候选, 避免误触发立即重绘
    state_ = State::Connected;
    LOG_INF("PHXFER", "WiFi already connected: SSID='%s' IP=%s", connectedSSID_.c_str(), connectedIP_.c_str());
    startWebServer();  // 直接起服务, 出 QR
    requestUpdate();
    return;
  }

  // 3. 无可用凭据(无 lastSsid 且无任何已存网络) → 提示"请先配置 Wi-Fi"
  if (!cred) {
    state_ = State::ConfigureWifi;
    LOG_INF("PHXFER", "No saved Wi-Fi credential (no lastSsid & no credentials); prompt configure Wi-Fi");
    requestUpdate();
    return;
  }

  // 4. 有凭据但未连 → 起后台 pthread 连接(阻塞版 connectSavedWifiBlocking, 不冻主线程/不触发 TWDT)
  //    [2026-10-09] 重试场景: 旧 ctx_ 可能仍被上一轮 worker 持有(共享指针)。先标 cancelled 让它
  //    丢弃结果(worker 见本文件 connectTrampoline 的 cancelled 分支), 再换新 ctx_,
  //    避免上一轮的旧结果覆盖新一轮状态。
  if (ctx_) ctx_->cancelled = true;
  ctx_ = std::make_shared<TransferCtx>();
  {
    std::lock_guard<std::mutex> lk(ctx_->mtx);
    ctx_->ready = false;
    ctx_->cancelled = false;
    ctx_->hasCred = true;
    ctx_->connected = false;
    ctx_->connectFailed = false;
    ctx_->ssid = cred->ssid;        // 明文凭据按值拷入 ctx, worker 只读
    ctx_->password = cred->password;
  }
  state_ = State::Connecting;

  // 作用: wifiRequestActive() —— 标记"Wi-Fi 仍需开启", 取消任何待执行的延迟关闭(宽限期内重进不重连)。
  wifiRequestActive();

  // 作用: TaskWorker::instance().submit(fn) —— 把阻塞连网交常驻 pthread(fn 在调用方栈构造, 捕获 ctx 共享指针)。
  //       队列满则退回"连接失败"提示兜底。绝不运行时 pthread_create(避免堆碎片 rc=12)。
  auto* holder = new std::shared_ptr<TransferCtx>(ctx_);
  if (!TaskWorker::instance().submit(std::bind(&PhoneTransferActivity::connectTrampoline, holder))) {
    LOG_ERR("PHXFER", "connect TaskWorker submit failed; fallback to ConnectFailed prompt");
    delete holder;
    state_ = State::ConnectFailed;  // 排不进队列: 直接提示连接失败(可点确认键重试)
  }
  requestUpdate();
}

// ===========================================================================
// connectTrampoline —— 后台 pthread 连接(由 TaskWorker 调用)
// ===========================================================================
void* PhoneTransferActivity::connectTrampoline(void* arg) {
  // 作用: 接管堆上的 shared_ptr<TransferCtx>, 保证 ctx 在 worker 运行期间不被释放。
  std::unique_ptr<std::shared_ptr<TransferCtx>> holder(reinterpret_cast<std::shared_ptr<TransferCtx>*>(arg));
  std::shared_ptr<TransferCtx> ctx = std::move(*holder);

  // 作用: connectSavedWifiBlocking(ssid, password, tag, 20000) -> bool —— 重新拉起 STA 协议栈 →
  //       扫描确认 SSID 可见 → setAutoReconnect(false) → 非阻塞 begin → 阻塞轮询直到
  //       WL_CONNECTED 且拿到非 0 IP 或 20s 超时; 期间 delay(200)+yield()+resetTaskWatchdogIfSubscribed() 喂狗。
  //       凭据由主线程解析好传入, 本函数不读 SD/NVS。返回 true=已真正连上。
  const bool on = connectSavedWifiBlocking(ctx->ssid, ctx->password, "PHXFER", 20000);

  std::lock_guard<std::mutex> lk(ctx->mtx);
  if (ctx->cancelled) {
    // Activity 已退出: 连上也要释放射频, 丢弃结果, 避免访问已销毁界面。
    if (on) wifiScheduleDeferredOff(kWifiDeferMs);
    ctx->ready = true;
    return nullptr;
  }
  if (on) {
    // 作用: WiFi.localIP()/SSID()/RSSI() —— 取连接后的实际 IP/SSID/信号强度, 回填给主线程渲染。
    ctx->connected = true;
    ctx->ip = WiFi.localIP().toString().c_str();
    ctx->ssidOut = WiFi.SSID().c_str();
    ctx->rssi = WiFi.RSSI();
  } else {
    // 连不上(AP 不在范围/认证失败/超时): 置 connectFailed, 延迟关射频(宽限期内重试可省一次重连)。
    ctx->connectFailed = true;
    wifiScheduleDeferredOff(kWifiDeferMs);
  }
  ctx->ready = true;
  return nullptr;
}

// ===========================================================================
// onExit —— 标记取消 + 停止 Web 服务 + 延迟关射频(消费者角色)
// ===========================================================================
void PhoneTransferActivity::onExit() {
  // [2026-09-22 修复] 记录"返回父界面"路径, 使退出驱动的静默重启(下方 _prevFb 恢复失败时)能回到上一界面
  //   (而非默认主页): 与 VRCode/CrossPointWebServerActivity 的 returnNavPath_ 机制一致。父界面由构造参数传入
  //   (Settings 传 kNavSettings, SyncApp 传默认 kNavHome), 故此处无需写死。main.cpp 的 kNavSettings 分支据此
  //   恢复设置列表并定位到原选中项。
  recordNavigation(returnNavPath_, returnListIndex_);
  Activity::onExit();

  // [2026-11-24 传书页用内置简体字·退出恢复] 解除重载抑制 —— 回到首页/阅读器后, 若遇到
  //   flash 烘焙字盖不住的中文(书名/16pt 弹窗标题), CJK miss 钩子自动走【全量】路径重载
  //   SD 字体。此时 Web 服务已停, 堆是空的, 全量恢复安全。
  sdFontSystem.releaseForUiOnlyPage();

  LOG_DBG("PHXFER", "Free heap at onExit: %d bytes", ESP.getFreeHeap());

  // 标记取消: 后台 worker 看到后丢弃连接结果, 不访问已销毁的界面。
  if (ctx_) ctx_->cancelled = true;

  // 停止 Web 服务(若有) —— 先释放尽量多内存, 再尝试重建 _prevFb。
  if (webServer_) {
    webServer_.reset();
  }

#ifdef FLASH_SOFT_DU
  // [2026-11-10 退出即回收(FLASH_SOFT_DU)] 用户指令"退出的时候回收该回收的内存, 不要有遗留":
  //   入口已改为静默重启(重进必经重启), "宽限期免重连"不再有价值 —— 改为退出立即 WIFI_OFF
  //   整套拆驱动回收(pioarduino 3.x: espWiFiStop→wifiLowLevelDeinit→esp_wifi_deinit + netif
  //   销毁, 驱动内存归还堆)。worker 已取消(ctx_->cancelled) + Web 服务已 reset, 立即关安全;
  //   若之前有残留的延迟关闭排程, wifiKeepAliveTick 到期再关一次幂等无害。
  WiFi.mode(WIFI_OFF);  // 作用: 停射频 + esp_wifi_deinit 整套回收, 下次进入自动 re-init
#else
  // 延迟关射频(消费者角色, 不立即关; 宽限期内重进可免重连)。
  // 作用: wifiScheduleDeferredOff(ms) —— 排定一个可被 wifiRequestActive() 取消的延迟关闭。
  wifiScheduleDeferredOff(kWifiDeferMs);
#endif
  serverRunningSinceMs_ = 0;

  // [2026-09-22 修复] 退出 baseless 模式后必须立即确认能重建 52KB _prevFb 差分基准:
  //   setBaselessMode(false) 仅清 _baselessMode 标志, 不会主动重建 _prevFb; 重建的唯一可靠时机是
  //   此处 ensurePrevFrameBuffer()。若堆已碎片化(largest<52KB, 见实机日志 30.9KB)导致分配失败,
  //   必须立即 silentRestart() 整理堆碎片, 而非依赖下一界面首帧 displayBuffer 的"静默降级全刷"
  //   (会让所有后续界面永久全刷, 违反 2026-09-22 铁律)。与 ImageViewer/PhonePush/CloudBookDownload/
  //   SystemUpdate/VRCode 的 onExit 守卫一致。
  // [2026-11-09 黑基准差分] 先退出黑基模式再退出 baseless(顺序与 EPUB/电脑传输 onExit 一致):
  //   setBlackBaseMode(false) 恢复驱动"prev==nullptr 写全白"的默认语义 —— 若遗漏, 后续
  //   baseless 全刷路径 prev 恒被跳过 0x10 写入, 控制器 old RAM 残留黑基准, 下个界面的
  //   全刷/差分基准全错。随后的 ensurePrevFrameBuffer 重建 + forceFullClearNext 全清在
  //   下屏完成白底重建, 与常规 baseless 退出路径一致。
#ifdef FLASH_SOFT_DU
  // [2026-11-10 黑基常开化] 黑基为全局默认, 退出【不关】(下一页无缝衔接黑基差分);
  //   ensure/forceFullClear 白底重建块跳过(黑基下 ensure 恒 true 不分配, 无失败即无
  //   silentRestart 路径, 52KB 退休)。baseless 标志照常复位(幂等, 黑基分支不消费它)。
  display.setBaselessMode(false);
  display.releasePrevFrameBuffer();
#else
  display.setBlackBaseMode(false);
  display.setBaselessMode(false);
  if (display.ensurePrevFrameBuffer()) {
    display.forceFullClearNext();
    LOG_INF("PHXFER", "restored _prevFb on exit, forceFullClearNext armed");
  } else {
    LOG_ERR("PHXFER", "failed to restore _prevFb on exit (heap fragmented), silent restart");
    // [2026-10-20] 软重启前弹"正在跳转"toast...(与 VRCode 范式一致)。
    GUI.drawPopup(renderer, tr(STR_JUMPING));
    delay(1200);  // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏可见
    silentRestart();
    return;
  }
#endif
}

// ===========================================================================
// startWebServer —— 创建并启动 CrossPointWebServer 实例(与 CrossPointWebServerActivity::startWebServer 同款)
// ===========================================================================
void PhoneTransferActivity::startWebServer() {
  LOG_DBG("PHXFER", "Starting web server...");

  // [2026-09-15 优化] 原"构造前释放 _prevFb + 低堆预检<20KB"逻辑已移除:
  //   - _prevFb 在 onEnter 已通过 setBaselessMode(true) 释放并进入全刷模式(后续全刷);
  //   - 检测改为"真正分配失败才重启"。
  //   【关键】本固件以 -fno-exceptions 编译, C++ 异常被整体禁用: try/catch(bad_alloc) 无法捕获,
  //   且任何 new 失败抛 bad_alloc 会直接 std::terminate(即之前的 abort)。故改用 new(std::nothrow):
  //   分配失败返回 nullptr(即"返回分配内存错误"), 判空即写 type=3 静默重启。这比异常更符合"返回错误"语义。
  webServer_.reset(new (std::nothrow) CrossPointWebServer());
  if (!webServer_) {
    LOG_ERR("PHXFER", "web server allocation failed (nullptr) -> silent restart (type=3)");
    NvsStore::instance().setReopenFile(3, "");  // type=3 = 重启后重进 PhoneTransfer
    // [2026-10-20] 软重启前弹"正在跳转"toast...(与 VRCode 范式一致)。
    GUI.drawPopup(renderer, tr(STR_JUMPING));
    delay(1200);  // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏可见
    silentRestart();                            // target=home + ESP.restart(), 不返回
    return;
  }
  webServer_->begin();

  // [WEB 低堆重启 2026-09-01] 打开"堆闸门低堆静默重启"开关: 当 /files(48KB) 等大页面因
  //   DRAM < 20KB 被闸门拦下时, 发完 503 兜底页后触发 silentRestartToPhoneTransfer()
  //   (软重启整理堆 -> 跳过开机动画 -> 直达本页重新连 Wi-Fi 出 QR)。函数内部自带
  //   防循环计数(5 分钟窗口内最多连续 3 次, 超出退回主页), 不会无限重启。
  webServer_->setLowHeapRestartEnabled(true);

  if (webServer_->isRunning()) {
    LOG_DBG("PHXFER", "Web server started successfully");
    // [2026-09-14] 服务起来了 = 堆已恢复健康: 清零"传书低堆重启"预算(type=3/4/5 共用,
    //   只统计连续失败), 下次再低堆从 1 重新数, 不累积误伤。
    transferRestartBudgetReset();
    requestUpdate();
    serverRunningSinceMs_ = millis();  // 记录服务启动时刻(Wi-Fi 健康检查用, 不再用于延迟释放 _prevFb)
  } else {
    LOG_ERR("PHXFER", "ERROR: Failed to start web server!");
    webServer_.reset();
    // 起服务失败: 退化到"连接失败"提示界面(至少让用户能 Back 退出)
    state_ = State::ConnectFailed;
  }
}

// ===========================================================================
// loop —— 处理输入 + 后台连接结果采纳 + Web 服务轮询 + Wi-Fi 健康检查
// ===========================================================================
void PhoneTransferActivity::loop() {
  // Back 键: 退出回设置页(launchOverSettings 垫在栈底)。
  // [2026-11-14 e39p1_touch] 底部"Back"提示词点击也走这里: wasPressed(Back) 内含
  //   wasHintBarTap() → wasScreenTapped()。下方 handleClient() 紧循环每 64 次迭代会
  //   额外调 mappedInput.update(), 该调用现已在 MappedInputManager::update() 里保存并
  //   写回本帧触摸边沿, 否则 tap 会在查 Back 之前被 InputManager::update() 清零。
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    finish();
    return;
  }

  // [2026-10-09] 连接失败态: 确认键 = "重试" —— 用同一凭据重新起一次后台连接。
  //   背景: connectSavedWifiBlocking 已改为"不自动重试、单轮耐心等 30s、失败即返回 false",
  //   故在此补用户手动重试入口, 避免失败后只能 Back 退出重进界面。
  if (state_ == State::ConnectFailed && mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    LOG_INF("PHXFER", "retry Wi-Fi connect (confirm pressed in ConnectFailed)");
    startConnect();  // 复用 onEnter 的连网流程(复用当前连接 / 重新后台连 / 提示配置)
    requestUpdate();
    return;
  }

  // ── 连接中分支: 等后台 worker 回填结果 ───────────────────────────────
  if (state_ == State::Connecting && ctx_) {
    bool ready = false, cancelled = false, connected = false;
    std::string ip, ssidOut;
    int rssi = 0;
    {
      std::lock_guard<std::mutex> lk(ctx_->mtx);
      ready = ctx_->ready;
      cancelled = ctx_->cancelled;
      connected = ctx_->connected;
      ip = ctx_->ip;
      ssidOut = ctx_->ssidOut;
      rssi = ctx_->rssi;
    }
    if (!ready) {
      return;  // 还在连, 本帧只等 Back(上面已处理)
    }
    if (cancelled) return;  // 已被 onExit 取消
    if (connected) {
      connectedIP_ = ip;
      connectedSSID_ = ssidOut;
      lastWifiBars_ = barsForRssi(rssi, 0);
      state_ = State::Connected;
      startWebServer();  // 连接成功: 起服务出 QR
    } else {
      state_ = State::ConnectFailed;  // 连不上: 英文提示
    }
    requestUpdate();
    return;
  }

  // ── 已连接 + Web 服务运行中 ──────────────────────────────────────────
  if (state_ == State::Connected && webServer_ && webServer_->isRunning()) {
    // [2026-09-15 优化] _prevFb 已在 onEnter 经 setBaselessMode(true) 释放并进入全刷模式,
    //   baseless 模式下 ensurePrevFrameBuffer() 永不重建 _prevFb, 故服务运行期 52KB 持续可用,
    //   不再需要首帧后延迟释放 / ping-pong 再释放。

    // Wi-Fi 健康检查(每 2 秒一次, 与 CrossPointWebServerActivity 同款逻辑)
    static unsigned long lastWifiCheck = 0;
    static int consecutiveDisconnects = 0;
    static unsigned long firstDisconnectAt = 0;

    if (millis() - lastWifiCheck > 2000) {
      lastWifiCheck = millis();
      const wl_status_t ws = WiFi.status();

      if (ws != WL_CONNECTED) {
        if (consecutiveDisconnects == 0) {
          firstDisconnectAt = millis();
        }
        consecutiveDisconnects++;
        LOG_DBG("PHXFER", "WiFi not connected (status=%d, consecutive=%d)", ws, consecutiveDisconnects);

        if (millis() - firstDisconnectAt > WIFI_ABANDON_MS) {
          LOG_DBG("PHXFER", "WiFi unavailable for >%lu s; exiting", WIFI_ABANDON_MS / 1000UL);
          finish();
          return;
        }
        requestUpdate();  // 断连时重绘(状态行会变)
      } else {
        if (consecutiveDisconnects > 0) {
          LOG_DBG("PHXFER", "WiFi recovered after %d checks", consecutiveDisconnects);
          consecutiveDisconnects = 0;
          firstDisconnectAt = 0;
        }
        const int rssi = WiFi.RSSI();
        const int bars = barsForRssi(rssi, lastWifiBars_);
        if (bars != lastWifiBars_) {
          // [2026-09-15 修复] baseless 全刷模式下任何 requestUpdate() 都是整屏全刷;
          //   RSSI 在信号边界附近会抖动, 使 bars 在相邻档位反复跳变 → 周期性全刷。
          //   去抖: 仅当新 bars 值连续 2 次(约 4s)健康检查都一致时才提交并重绘,
          //   既消除边界抖动造成的闪屏, 也不漏掉真实的持续信号变化。
          if (bars == wifiBarsCandidate_) {
            lastWifiBars_ = bars;
            wifiBarsCandidate_ = -1;
            requestUpdate();
          } else {
            wifiBarsCandidate_ = bars;  // 首次出现, 等下一轮确认
          }
        }
      }
    }

    // HTTP 请求处理循环(与 CrossPointWebServerActivity::loop 同款: 高频轮询 + 喂狗 + yield)
    resetTaskWatchdogIfSubscribed();
    constexpr int MAX_ITERATIONS = 500;
    for (int i = 0; i < MAX_ITERATIONS && webServer_->isRunning(); i++) {
      // 作用: webServer->handleClient() —— 从 lwIP TCP 栈取一个已连接 client,
      //       解析 HTTP 请求, 分发到对应 handler(/files, /api/*, WebDAV 等), 发送响应后关闭连接。
      webServer_->handleClient();
      if ((i & 0x1F) == 0x1F) resetTaskWatchdogIfSubscribed();
      if ((i & 0x3F) == 0x3F) {
        yield();
        mappedInput.update();
        if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
          finish();
          return;
        }
      }
    }

    // [2026-09-04 任务3] 上传状态增量检测: 仅 inProgress 翻转或新完成(lastCompleteAt 变化)时触发重绘。
    //   [2026-09-07 诊断 LOG] 加 UPSTATS 日志, 用户实测可肉眼比对状态带是否该出现。
    {
      const auto up = webServer_->getWsUploadStatus();
      if (up.inProgress != uploadWasInProgress_ || up.lastCompleteAt != uploadLastCompleteAt_) {
        LOG_DBG("PHONE", "UPSTATS flip: inProgress=%d->%d filename='%s' lastComplete='%s' (at=%lu -> %lu)",
                uploadWasInProgress_ ? 1 : 0, up.inProgress ? 1 : 0,
                up.filename.c_str(), up.lastCompleteName.c_str(),
                uploadLastCompleteAt_, up.lastCompleteAt);
        uploadWasInProgress_ = up.inProgress;
        uploadLastCompleteAt_ = up.lastCompleteAt;
        requestUpdate();
      }
    }
    return;
  }

  // ── ConfigureWifi / ConnectFailed / 连接中未就绪: 仅等 Back ───────────
}

// ===========================================================================
// render —— 根据 state_ 分三条路径渲染(连接中/已连接/提示)
// ===========================================================================
void PhoneTransferActivity::render(RenderLock&&) {
  renderer.clearScreen();

  switch (state_) {
    case State::ConfigureWifi:
      // 无可用凭据(无 lastSsid 且无任何已存网络): 提示先配置 Wi-Fi —— 两行现在【都】走 i18n。
      // [2026-09-18 修复] 第二行原为硬编码英文字面量("then open Phone Transfer again."),
      //   从不经过 tr(), 导致日文/中文界面第二行仍显示英文(用户截图反馈)。
      //   改用新增 i18n 键 STR_PHONE_TRANSFER_REOPEN_HINT(定义见 lib/I18n/translations/*.yaml)。
      // 副作用(正向): 中文/日文下第二行同样经 CJK 回退字体渲染, 与第一行同字号(14pt), 字号不一致随之消失。
      renderPrompt(tr(STR_CONNECT_WIFI_FIRST), tr(STR_PHONE_TRANSFER_REOPEN_HINT));
      break;
    case State::ConnectFailed:
      // 连不上(AP 不可达/认证失败/超时): 提示走 i18n
      // [2026-10-09] 第三参 = 确认键文案: tr(STR_RETRY)("重试"/"Retry"/"再試行"), 点确认重新连一次。
      renderPrompt(tr(STR_WIFI_CONN_FAILED), tr(STR_PLEASE_RETRY_WIFI), tr(STR_RETRY));
      break;
    case State::Connecting:
      renderConnecting();
      break;
    case State::Connected:
      renderWithWifi();
      break;
  }
}

// ===========================================================================
// renderPrompt —— 居中两行提示 + Back 按钮(+ 可选确认键)(ConfigureWifi / ConnectFailed 共用)
// ---------------------------------------------------------------------------
// 【入参】line1 —— 第一行(粗体, UI_12); line2 —— 第二行(常规, UI_10);
//        confirmLabel —— 确认键文案, 默认空(不显示)。ConnectFailed 传 tr(STR_RETRY)。
// ===========================================================================
void PhoneTransferActivity::renderPrompt(const char* line1, const char* line2, const char* confirmLabel) const {
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const auto& metrics = UITheme::getInstance().getMetrics();

  // Header: "Phone Transfer"
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                 tr(STR_PHONE_TRANSFER), nullptr);

  const int height12 = renderer.getLineHeight(UI_12_FONT_ID);
  const int height10 = renderer.getLineHeight(UI_12_FONT_ID);

  // 居中两行提示
  int centerY = pageHeight / 2 - height10;
  renderer.drawCenteredText(UI_12_FONT_ID, centerY, line1, true, EpdFontFamily::BOLD);
  centerY += height12 + 8;
  renderer.drawCenteredText(UI_12_FONT_ID, centerY, line2, true);

  // 底部 ButtonHint: Back + (可选)确认键
  //   [2026-10-09] confirmLabel 非空才显示确认键: ConnectFailed 传 tr(STR_RETRY) 支持原地重试;
  //   ConfigureWifi 态传空 —— 没凭据时重试无意义, 只能 Back 出去配置。
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), confirmLabel, "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}

// ===========================================================================
// renderConnecting —— 连接中居中提示 + Back 按钮
// ===========================================================================
void PhoneTransferActivity::renderConnecting() const {
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const auto& metrics = UITheme::getInstance().getMetrics();

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                 tr(STR_PHONE_TRANSFER), nullptr);

  // 居中提示: 走 i18n
  const int height12 = renderer.getLineHeight(UI_12_FONT_ID);
  int centerY = pageHeight / 2 - height12 / 2;
  renderer.drawCenteredText(UI_12_FONT_ID, centerY, tr(STR_CONNECTING_WIFI), true);

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}

// ===========================================================================
// renderWithWifi —— 有 Wi-Fi 时渲染完整界面(截图布局: 步骤 + 注意事项 + QR 码)
// ---------------------------------------------------------------------------
// 布局(竖屏 Portrait 768x552):
//   ┌──────────────────────────────────┐
//   │ [Header] Phone Transfer         │  topPadding + headerHeight
//   │ [SubHeader] <SSID>  [WiFi bars] │  tabBarHeight
//   │                                  │
//   │ 1. Please use your phone to     │  stepFont(UI_10), 左对齐 + 与 Step 2 同色
//   │    scan the QR code below        │  (contentSidePadding 起步, 无 BOLD)
  //   │ 2. Tap "Select Files", choose   │
  //   │    the files to upload, then    │
  //   │    tap "Upload"                 │
//   │                                  │
//   │ Note:                           │  noteHeader(BOLD UI_12)
//   │ 1. Keep reader near router...   │  noteFont(UI_12), 左对齐+自动换行
//   │ 2. Phone and reader same net... │
//   │ 3. If transfer fails, use PC    │
//   │                                  │
//   │     ┌────────────┐              │  QR code(居中大块正方形)
//   │     │  QR CODE   │              │  payload = http://<IP>/
//   │     └────────────┘              │
//   │                                  │
//   │ << Back                          │  buttonHints
//   └──────────────────────────────────┘
// ===========================================================================
void PhoneTransferActivity::renderWithWifi() const {
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const auto& theme = UITheme::getInstance();
  const auto& metrics = theme.getMetrics();

  // ── Header + SubHeader(Wi-Fi 状态 + 信号指示) ──────────────────────
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                 tr(STR_PHONE_TRANSFER), nullptr);

  const int subHeaderTop = metrics.topPadding + metrics.headerHeight;
  GUI.drawSubHeader(renderer, Rect{0, subHeaderTop, pageWidth, metrics.tabBarHeight},
                    connectedSSID_.c_str());
  renderWifiIndicator(subHeaderTop);

  // ── 字体常量 ─────────────────────────────────────────────────────
  const int stepFont = UI_12_FONT_ID;           // 步骤文案字号(与截图一致: 较小)

  // [2026-09-15 修复] 中文界面下, 步骤与注意事项文案含 CJK 字符, drawText 会经
  //   fallbackFontMap_ 改走 14pt CJK 字体(NOTOSANSSC_UI_14),
  //   其 advanceY 明显大于 UI_10 / UI_12 拉丁字号。若仍用拉丁字号行高排中文行, 行与行
  //   会上下拥挤甚至重叠(用户反馈"最开始的 1、2 上下很拥挤")。
  //   这里按当前语言取"实际绘制字号"的行高: CJK 语言用 CJK 14pt 行高, 拉丁语言仍用
  //   原 UI_10 / UI_12 行高 —— 英文布局完全不变, 仅中文放宽行距消除拥挤。
  //   [2026-10-26] 日文已移除, CJK 语言只剩 ZH, 原 JP 分支删除。
  const Language curLang = I18n::getInstance().getLanguage();
  const bool isCjkLang = (curLang == Language::ZH);
  auto effectiveLineH = [&](const int hostFontId) -> int {
    if (!isCjkLang) return renderer.getLineHeight(hostFontId);
    return renderer.getLineHeight(NOTOSANSSC_UI_14_FONT_ID);
  };
  const int stepLineH = effectiveLineH(stepFont);

  const int noteFont = UI_12_FONT_ID;           // 注意事项字号(用户要求调大)
  const int noteLineH = effectiveLineH(noteFont);

  const int maxTextW = pageWidth - 2 * (metrics.contentSidePadding + 8);  // 文字区最大宽度(左右各留 padding+buffer)

  // [2026-11-17 修复 英文 Step1/Step2 尾部被截断] drawText 只画单行、不自动折行。
  //   原 Step1 靠译文里的显式 \n 手工拆行, 一旦文案改回单行(现英文 "1. Scan the QR code
  //   below with your phone" 共 41 字符)就超出 maxTextW 被右边界硬裁; Step2 第一行同样是
  //   整行拼接后直接画。这里把 Note 区已在用的按宽度折行算法(UTF-8 字符边界回退 + 空格
  //   回退)抽成共用工具, Step1/Step2/NOTE 一律按实际像素宽度折行 —— 文案多长都不会截断,
  //   以后改译文也无需再手工维护 \n。
  // 【作用】把一段文本按 maxW 像素宽折成多行, 逐行 drawText 并推进 cursorY。
  //   UTF-8 多字节字符不会被切断(回退到 lead byte), 行尾优先在空格处断开(且仅当空格
  //   在该行后半段, 避免中文 "1. " 编号前缀被当成断点造成孤行), 超长 token 按字符硬断。
  // 【入参】text: 待绘制文本(可空, 空则直接返回); fontId: 字体 id;
  //         lineH: 该字体行高; leftX: 每行左起点 x; maxW: 单行最大像素宽;
  //         cursorY: 当前行 y 的引用, 每画一行前进 lineH(调用后为下一行起点)。
  // 【返回值】void; 副作用是 cursorY 前进 (实际绘制行数 * lineH)。
  auto drawWrappedStepText = [&](const char* text, int fontId, int lineH, int leftX, int maxW,
                                 int& cursorY) {
    if (text == nullptr || *text == '\0') return;
    std::string remaining = text;
    while (!remaining.empty()) {
      int len = static_cast<int>(remaining.size());
      // 作用: getTextWidth() 量出 [0,len) 子串的像素宽, 逐字节回退直到能塞进 maxW。
      while (len > 0) {
        const int tw = renderer.getTextWidth(fontId, remaining.substr(0, len).c_str());
        if (tw <= maxW) break;
        --len;
      }
      // UTF-8 字符边界回退: 断点落在续字节(0x80..0xBF)时回退到 lead byte, 避免半个字乱码。
      while (len > 0 && len < static_cast<int>(remaining.size()) &&
             (static_cast<unsigned char>(remaining[len]) & 0xC0) == 0x80) {
        --len;
      }
      if (len == 0) len = 1;
      if (len < static_cast<int>(remaining.size())) {
        int lastSpace = -1;
        for (int i = 0; i < len; ++i) {
          if (remaining[i] == ' ') lastSpace = i;
        }
        // 仅当空格在本行后半段才回退到它, 保住内容; 否则按字符硬断(CJK 无空格/超长 token)。
        if (lastSpace > len / 2) len = lastSpace;
      }
      const std::string line = remaining.substr(0, len);
      // 作用: drawText() 在 (leftX, cursorY) 画一行黑字, 自身不折行(第 5 参 black 是颜色)。
      renderer.drawText(fontId, leftX, cursorY, line.c_str(), true);
      cursorY += lineH;
      int next = len;
      while (next < static_cast<int>(remaining.size()) && remaining[next] == ' ') ++next;
      remaining = remaining.substr(next);
    }
  };

  // ── 光标 Y: SubHeader 下方起步 ────────────────────────────────────
  int y = subHeaderTop + metrics.tabBarHeight + metrics.verticalSpacing * 2;

  // ── Step 1: 走 i18n(中文/日文界面显示对应翻译, 不再硬编码英文) ──
  //   排版: 左对齐 + 与下方 Notes 块同起点(metrics.contentSidePadding), 字体颜色
  //         与 Step 2 一致(去掉 BOLD 标志 → 与 Step 2 同字重/同色)。
  //   [2026-11-17 修复] 改用 drawWrappedStepText 按像素宽自动折行, 不再依赖译文里的
  //     显式 \n —— 英文单行 41 字符会被右边界硬裁, 中文短句仍只画一行(布局零变化)。
  //   【作用】取当前语言的 Step1 文案并按 maxTextW 折行绘制, 下移光标。
  //   【入参】无(读 tr(STR_PHONE_TRANSFER_STEP1))。
  //   【返回值】无; 副作用是 y 前进 (实际行数 * stepLineH) + 4。
  {
    const std::string step1 = tr(STR_PHONE_TRANSFER_STEP1);  // 作用: 取当前语言的 Step1 文案
    drawWrappedStepText(step1.c_str(), stepFont, stepLineH, metrics.contentSidePadding, maxTextW, y);
  }
  y += 4;  // 原 Step1 与 Step2 之间的固定间隙, 保持在"最后一行之后"只加一次

  // ── Step 2: tap 选择文件, 选择需要上传的文件, 然后点上传
  //   截图第 2 行"点击选择文件..."的英文对应版。
  //   排版: 与 Step 1 同 x 起点, 左对齐, 续行保留 3 字符缩进使其与 "Tap" 对齐。
  //   注意 Step 2 用 std::string 拼接插入 tr(STR_SELECT_FILES) / tr(STR_UPLOAD_ALL),
  //   让中文/日文 UI 也能选对应翻译的"Select Files"/"Upload"。
  {
    // 走 i18n: 前后缀框架文本(STR_PHONE_TRANSFER_STEP2_PREFIX/MID/WRAP)随语言切换,
    //   中间仍嵌入 tr(STR_SELECT_FILES)/tr(STR_UPLOAD_ALL) 让按钮名也本地化。
    std::string line2 = std::string(tr(STR_PHONE_TRANSFER_STEP2_PREFIX)) + tr(STR_SELECT_FILES)
                        + tr(STR_PHONE_TRANSFER_STEP2_MID);
    // 作用: 按 maxTextW 自动折行绘制 Step2 第一行(英文拼接后超宽, 原直接画被裁尾)。
    drawWrappedStepText(line2.c_str(), stepFont, stepLineH, metrics.contentSidePadding, maxTextW, y);
  }
  {
    std::string line3 = std::string(tr(STR_PHONE_TRANSFER_STEP2_WRAP)) + tr(STR_UPLOAD_ALL) + "\"";
    // 作用: 按 maxTextW 自动折行绘制 Step2 续行(同样防超宽被裁)。
    drawWrappedStepText(line3.c_str(), stepFont, stepLineH, metrics.contentSidePadding, maxTextW, y);
  }
  // [2026-11-11 用户要求] 收紧 Step2 与 Note("注意：")之间的间隙:
  //   原为 metrics.verticalSpacing * 2(BaseTheme 下 = 20px)。中文界面所有文本行走
  //   CJK 14pt fallback(advanceY=42px, 是英文 UI_12 行高的 ~3 倍), 文本块已占大半屏,
  //   QR 区被高度卡死(qrSide = min(contentWidth, qrAreaHeight, kQrMaxSide), 此屏
  //   qrAreaHeight 远小于 360 封顶) —— 文本块每省 1px, QR 边长直接 +1px。
  //   改为固定 4px 间隙(空出 16px 全部让给 QR 区); 英文界面同样受益, 无副作用。
  //   [2026-11-17] 原此处的 y += stepLineH 是给 line3 那一行预留的; 现折行工具已按实际
  //     行数推进 y, 故这里只加间隙, 不再加行高(否则 Step2 与 Note 间多出一行空行)。
  constexpr int kStepToNoteGap = 4;
  y += kStepToNoteGap;

  // ── Note header: "Note:" (粗体左对齐, 与截图"注意："一致) ─────────
  // 走 i18n: STR_NOTE_LABEL 暂未单独建键(只有几处用), 这里直接用 STR_NOTE_PREFIX
  renderer.drawText(noteFont, metrics.contentSidePadding, y, tr(STR_NOTE_PREFIX), true, EpdFontFamily::BOLD);
  y += noteLineH + 4;

  // ── Notes 1-3 (左对齐 + 自动换行, 与 CrossPointWebServerActivity 的 drawNoteBlock 同算法) ──
  //   noteLeftX = contentSidePadding(20) + 6(buffer) = 26
  //   noteMaxWidth = pageWidth - 26 - 6 = 520
  constexpr int noteSidePadding = 6;
  constexpr int noteLineGap = 2;
  constexpr int noteGap = 4;
  const int noteLeftX = metrics.contentSidePadding + noteSidePadding;
  const int noteMaxW = pageWidth - noteLeftX - noteSidePadding;

  auto drawNote = [&](const char* text) {
    if (text == nullptr || *text == '\0') return;
    std::string remaining = text;
    while (!remaining.empty()) {
      int len = static_cast<int>(remaining.size());
      while (len > 0) {
        const int tw = renderer.getTextWidth(noteFont, remaining.substr(0, len).c_str());
        if (tw <= noteMaxW) break;
        --len;
      }
      // [2026-10-29 修复 中文乱码] UTF-8 字符边界回退: 上面的宽度循环按字节递减,
      //   断点可能落在多字节字符内部(如 "的" = E7 9A 84 被切成 [E7 9A]+[84]),
      //   行尾/行首各剩半个字 → 各画出一个 .notdef 菱形乱码(手机传书页 NOTE1 实测)。
      //   这里把断点回退到下一字符的起始字节(lead byte), 保证每行都是完整字符。
      while (len > 0 && len < static_cast<int>(remaining.size()) &&
             (static_cast<unsigned char>(remaining[len]) & 0xC0) == 0x80) {
        --len;
      }
      if (len == 0) len = 1;
      if (len < static_cast<int>(remaining.size())) {
        int lastSpace = -1;
        for (int i = 0; i < len; ++i) {
          if (remaining[i] == ' ') lastSpace = i;
        }
        // [2026-09-16 修复 "1." 孤行] 仅当空格足够接近断行点(能保住本行一半以上
        // 内容)才回退到空格。中文串里唯一的空格常在编号前缀 "1. " 处(index 2),
        // 原条件 lastSpace > 0 会把 len 拉回 2 → 画出 "1." 孤行、正文整段下移。
        // lastSpace <= len/2 时硬断在字符边界: CJK 文本本就无空格按字断行,
        // 超长 token(如 URL)也应当硬断而非回退。
        if (lastSpace > len / 2) len = lastSpace;
      }
      const std::string line = remaining.substr(0, len);
      renderer.drawText(noteFont, noteLeftX, y, line.c_str());
      y += noteLineH + noteLineGap;
      int next = len;
      while (next < static_cast<int>(remaining.size()) && remaining[next] == ' ') ++next;
      remaining = remaining.substr(next);
    }
    y -= noteLineGap;  // 撤销最后一条多余的 lineGap
    y += noteGap;       // note 间间距
  };

  // Note 1-3: 全部走 i18n(原硬编码英文, 中文/日文界面将显示对应翻译)
  drawNote(tr(STR_PHONE_TRANSFER_NOTE1));
  drawNote(tr(STR_PHONE_TRANSFER_NOTE2));
  drawNote(tr(STR_PHONE_TRANSFER_NOTE3));

  y -= noteGap;  // 撤销最后一条多余的 noteGap, 与 QR 区衔接

  // [2026-09-04 任务3] 屏底上传状态带预留高度: 在 ButtonHints 上方留一行, 收缩 QR 区避免重叠。
  const int statusFontId = UI_12_FONT_ID;
  const int statusLineH = renderer.getLineHeight(statusFontId);
  constexpr int kStatusGap = 4;
  const int statusBandH = statusLineH + kStatusGap;             // 状态行 + 与 button hints 的间隙
  const int statusY = pageHeight - metrics.buttonHintsHeight - statusLineH - kStatusGap;  // 状态行顶部(紧贴 button hints 上方)

  // ── QR Code + URL: 整体占剩余空间, 「2026-09-07」修复与状态带重叠 ─────
  //   根因: 之前 urlY = qrBounds.y + qrBounds.height + 8, 当 Notes + statusBandH 把 QR 区
  //         压得很扁(e39p1 qrAreaHeight≈72, qrSide≈72; e39p1_42 qrAreaHeight≈34)时, URL
  //         文字位于 qrBounds.y + qrSide + 8 ≈ 482/348, 与 statusY = 486/414 仅差 4px;
  //         1bpp 墨水屏上 22px 高的 UI_10 状态文字与 28px 高的 UI_12 URL 文字会同挤一行,
  //         用户截图里看到 "http://192.168.123.120/" 与 "Ready for upload" 黑乎乎叠在一起。
  //   修复: 把「QR + 8px gap + URL 行」视为整体高度 = qrSide + urlBlockH;
  //         仅当 qrAreaHeight 容纳得下 QR+URL 全部时才画 URL, 否则只画 QR
  //         (QR 已承载完整 URL, 即便不显示文字 URL, 手机扫码入口依旧保留);
  //         状态文字继续画, 与 QR/URL 永远不会撞行。
  const int hintsTop = pageHeight - metrics.buttonHintsHeight - statusBandH;
  const int qrMarginTop = 20;
  const int qrMarginBottom = 12;
  const int qrAreaTop = y + qrMarginTop;
  const int urlLineH = renderer.getLineHeight(UI_12_FONT_ID);
  const int urlBlockH = 8 + urlLineH;                       // QR -> 8px gap -> URL 行
  const int qrAreaHeight = hintsTop - qrAreaTop - qrMarginBottom;  // 整体可用高(QR+URL 块)
  const int contentWidth = pageWidth - 2 * metrics.contentSidePadding;
  constexpr int kQrMaxSide = 360;
  const int qrSide = std::min({contentWidth, qrAreaHeight, kQrMaxSide});

  // 同时画 QR + URL 的必要条件: 总高不超出可用区, 否则 URL 行会冲入 statusBand 与状态文字重叠。
  const bool fitsUrl = (qrSide + urlBlockH <= qrAreaHeight);

  if (qrSide > 0 && !connectedIP_.empty()) {
    // payload = 设备 HTTP URL(http://<IP>/), 手机扫码后浏览器直接打开文件管理页。
    // [2026-09-18 用户要求] 改回用设备实际 IP, 不再用 mDNS 域名 ai-reader.local:
    //   2026-09-16 为防止 DHCP IP 变化把 QR 固定成 ai-reader.local, 但用户实测手机扫码
    //   走 .local 域名常解析失败/打不开, 故回退为 http://<IP>/。connectedIP_ 在 onEnter
    //   (Wi-Fi 已连分支:126) 与 connectTrampoline(后台连上回填:197) 两处写入, 进到此
    //   分支时必非空(上方 qrSide > 0 && !connectedIP_.empty() 已 gate), 直接拼即可。
    const std::string url = std::string("http://") + connectedIP_ + "/";
    // 整体高度(含可选 URL)居中放置, 留 hintsTop 一段 buffer 不侵入 status band。
    const int totalH = fitsUrl ? (qrSide + urlBlockH) : qrSide;
    const int qrTop = qrAreaTop + std::max(0, (qrAreaHeight - totalH) / 2);
    const Rect qrBounds((pageWidth - qrSide) / 2, qrTop, qrSide, qrSide);
    // 作用: QrUtils::drawQrCode(renderer, bounds, payload) —— 在 bounds 矩形内渲染 QR 码。
    //       payload 是 URL 字符串, QR version 自动按长度选取(ECC_LOW), 上限 ~2953 字节。
    QrUtils::drawQrCode(renderer, qrBounds, url);

    // URL 文字(QR 码下方居中, 方便手动输入) —— 仅在 fitsUrl 时画, 否则让出空间避免重叠。
    if (fitsUrl) {
      const int urlY = qrBounds.y + qrBounds.height + 8;
      renderer.drawCenteredText(UI_12_FONT_ID, urlY, url.c_str(), true);
    }
  }

  // [2026-09-04 任务3] 屏底上传状态: "Uploading <filename>" / "Upload complete"(英文)。
  //   长文件名按屏宽(左右各留 contentSidePadding+8 buffer)截断补 "..."。
  //   [2026-09-07] 加 idle "Ready for upload" 分支: 用户实测手机扫码传书时也能一眼确认
  //   状态带区域是否有画上, 排查根因能省一轮 repro。
  if (webServer_ && webServer_->isRunning()) {
    const auto up = webServer_->getWsUploadStatus();
    if (up.inProgress) {
      const std::string prefix = std::string(tr(STR_UPLOADING_PREFIX)) + " ";
      const std::string ellipsis = "...";
      const int maxW = pageWidth - 2 * (metrics.contentSidePadding + 8);
      std::string name = up.filename;
      std::string label;
      if (renderer.getTextWidth(statusFontId, (prefix + name).c_str()) <= maxW) {
        label = prefix + name;
      } else {
        while (!name.empty()) {
          std::string cand = prefix + name + ellipsis;
          if (renderer.getTextWidth(statusFontId, cand.c_str()) <= maxW) { label = cand; break; }
          name.pop_back();
        }
        if (label.empty()) label = prefix + ellipsis;
      }
      renderer.drawCenteredText(statusFontId, statusY, label.c_str(), true);
    } else if (!up.lastCompleteName.empty()) {
      renderer.drawCenteredText(statusFontId, statusY, tr(STR_READY_FOR_UPLOAD), true);
    } else {
      renderer.drawCenteredText(statusFontId, statusY, tr(STR_READY_FOR_UPLOAD), true);
    }
  }

  // ── 底部 ButtonHint: 仅 Back ─────────────────────────────────────
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}

// ===========================================================================
// renderWifiIndicator —— 在 SubHeader 右侧画 Wi-Fi 信号强度条(4 格)
// ---------------------------------------------------------------------------
// 与 CrossPointWebServerActivity::renderWifiIndicator 完全同款:
//   - 4 个竖条(每格 BAR_WIDTH=4px, 间隔 BAR_GAP=2px), 总高 ICON_HEIGHT=14px
//   - 已填充格数 = lastWifiBars_(0..4, 由 barsForRssi 从 RSSI 换算)
//   - 无信号时画 X(两条对角线)
// ===========================================================================
void PhoneTransferActivity::renderWifiIndicator(int subHeaderTop) const {
  constexpr int BAR_COUNT = 4;
  constexpr int BAR_WIDTH = 4;
  constexpr int BAR_GAP = 2;
  constexpr int ICON_HEIGHT = 14;
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int iconWidth = BAR_COUNT * BAR_WIDTH + (BAR_COUNT - 1) * BAR_GAP;
  const int iconRight = renderer.getScreenWidth() - metrics.contentSidePadding;
  const int iconLeft = iconRight - iconWidth;
  const int iconBottom = subHeaderTop + metrics.tabBarHeight - metrics.verticalSpacing;

  const bool wifiUp = (WiFi.status() == WL_CONNECTED);
  if (wifiUp) {
    for (int i = 0; i < BAR_COUNT; i++) {
      const int barHeight = (i + 1) * ICON_HEIGHT / BAR_COUNT;
      const int x = iconLeft + i * (BAR_WIDTH + BAR_GAP);
      const int y = iconBottom - barHeight;
      if (i < lastWifiBars_) {
        renderer.fillRect(x, y, BAR_WIDTH, barHeight, true);   // 黑色填充 = 有信号
      } else {
        renderer.drawRect(x, y, BAR_WIDTH, barHeight, true);   // 空心框 = 无信号
      }
    }
  } else {
    // 无信号: 画 X(两条对角线, 与 WebServerActivity 一致)
    const int xSize = ICON_HEIGHT;
    const int x0 = iconRight - xSize;
    const int y0 = iconBottom - xSize;
    renderer.drawLine(x0, y0, x0 + xSize, y0 + xSize, 2, true);
    renderer.drawLine(x0, y0 + xSize, x0 + xSize, y0, 2, true);
  }
}
