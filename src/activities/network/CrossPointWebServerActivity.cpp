#include "CrossPointWebServerActivity.h"

#include <DNSServer.h>
#include <ESPmDNS.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>  // 全局 display 对象: setBaselessMode()/forceFullClearNext()/releasePrevFrameBuffer()
#include <I18n.h>
#include <new>           // std::nothrow (startWebServer 用 new(std::nothrow) 判空而非捕获异常)
#include <WiFi.h>

#include <cstddef>
#include <esp_heap_caps.h>  // heap_caps_get_largest_free_block(MALLOC_CAP_8BIT): 诊断 _prevFb 释放后的最大连续 DRAM 块

#include "MappedInputManager.h"
#include "NetworkModeSelectionActivity.h"
#include "SilentRestart.h"
#include "NvsStore.h"  // NvsStore::instance().setReopenFile(4/5,""): 低堆重启前写 type, 供重启后重进对应传书页
#include "SdCardFontSystem.h"  // 全局 sdFontSystem: suppressForUiOnlyPage() 卸载 SD 字体+抑制重载
#include "WifiCredentialStore.h"  // WIFI_STORE 宏 + getCredentials()(判定"是否有已存 Wi-Fi 配置")
#include "WifiSelectionActivity.h"
#include "activities/ActivityResult.h"  // 引入 WifiResult(std::get<WifiResult> 取连接结果)
#include "activities/network/CalibreConnectActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "I18nKeys.h"
#include "network/TaskWorker.h"     // TaskWorker::instance().submit()：常驻后台 pthread, 承接阻塞连网(不冻主线程)
#include "network/WifiReconnect.h"  // 引入 reconnectWifiFromWifiResult(WifiSelection 退出后重连) + connectSavedWifiBlocking / wifiRequestActive / wifiScheduleDeferredOff
#include "util/QrUtils.h"
#include "util/TaskWatchdog.h"

// [2026-09-18 修复] _prevFb 的释放时机改为「首帧渲染之后」(详见 .h 成员注释):
//   进入(onEnter)不再立即 setBaselessMode(true), 先渲染首帧(用 _prevFb 差分过渡),
//   记 enterMs_ 后由 loop() 延时 kReleasePrevFbDelayMs 才释放并起 Web 服务。旧的 kReleasePrevFbDelayMs
//   在 [2026-09-15] 一度移除, 现 [2026-09-18] 重新引入用于首帧后延迟释放。

namespace {
// AP Mode configuration
// [2026-08-24] 用户要求: 同步配图提示语,SSID="Ai-Reader" + WPA2-PSK 密码"12345678"。
//   strlen(AP_PASSWORD) >= 8 触发 CrossPointWebServerActivity.cpp:207-208 加密分支。
//   IP 不动(未调 softAPConfig, 仍用 ESP-IDF 默认 192.168.4.1); UI 上 IP 由调用方 WiFi.softAPIP() 动态取。
constexpr const char* AP_SSID = "Ai-Reader";
constexpr const char* AP_PASSWORD = "12345678";  // WPA2-PSK, 至少 8 字节
// [2026-09-16] mDNS 主机名: AP 与 STA(Computer Transfer) 共用, 改前为 "crosspoint"(http://crosspoint.local/)。
//   浏览器靠 mDNS 解析 .local, 故 STA 屏幕固定显示 http://ai-reader.local/ 即可, 不再跳动 IP。
constexpr const char* AP_HOSTNAME = "ai-reader";
constexpr uint8_t AP_CHANNEL = 1;
// [2026-10-09 对齐 Phone Transfer] 连网失败/退出时的射频延迟关闭宽限期(ms): 宽限期内重试可省一次重连。
//   与 PhoneTransfer/PhonePush/SystemUpdate 同值(10s); 非共享常量, 本地定义。
constexpr unsigned long kWifiDeferMs = 10000;
constexpr uint8_t AP_MAX_CONNECTIONS = 4;
constexpr int QR_CODE_WIDTH = 198;
constexpr int QR_CODE_HEIGHT = 198;

// DNS server for captive portal (redirects all DNS queries to our IP)
DNSServer* dnsServer = nullptr;
constexpr uint16_t DNS_PORT = 53;

void stopDnsServer() {
  if (!dnsServer) return;

  dnsServer->stop();
  delete dnsServer;
  dnsServer = nullptr;
}

void restartMdns(const char* hostname, const char* tag) {
  MDNS.end();
  if (MDNS.begin(hostname)) {
    LOG_DBG(tag, "mDNS started: http://%s.local/", hostname);
  } else {
    LOG_DBG(tag, "WARNING: mDNS failed to start");
  }
}

// 0..4 bars from RSSI (dBm), with 3 dBm hysteresis on currentBars to suppress flicker.
int barsForRssi(int rssi, int currentBars) {
  static constexpr int RISE_DBM[] = {-85, -75, -65, -55};
  static constexpr int FALL_DBM[] = {-88, -78, -68, -58};
  int bars = std::clamp(currentBars, 0, 4);
  while (bars < 4 && rssi >= RISE_DBM[bars]) bars++;
  while (bars > 0 && rssi < FALL_DBM[bars - 1]) bars--;
  return bars;
}

// [2026-08-31 新增 / 2026-08-31 调整] STA 模式 Notes 分点渲染: 按 maxWidth 自动换行 + 左对齐(x 起) + 行间 lineGap。
//   背景: 用户截图(2026-08-31)反馈 WEB activity Note 1/2/4 单行 drawCenteredText 越界(字符宽 > 552 逻辑屏宽时被切),
//         改为分点独立 wrap + 左右 margin + 左对齐, 字符不会越出 margin 边界; 用户 2026-08-31 要求 Note 区域整体靠左 + 字号调大。
//   行为:
//     1) 循环测量 remaining 的最长不超 maxWidth 的前缀, 作为本行;
//     2) 若仍有剩余, 在 [0,len) 内找最后一个空格处断行, 避免单词中间断开;
//     3) drawText 画本行, 左对齐于 x (x 已在调用方按 contentSidePadding+noteSidePadding 预留左 margin);
//     4) 跳过前导空格继续下一行;
//   参数:
//     fontId     — 字体 ID (本场景用 UI_12_FONT_ID, 在 UI_10 基础上调大一号)
//     x          — 首行左对齐 x 起点 (像素, = contentSidePadding + noteSidePadding)
//     y          — 首行 baseline y 起点
//     text       — 待分点文本
//     maxWidth   — 单行最大允许宽度 (像素, = pageWidth - x - noteSidePadding)
//     lineHeight — 单行高度 (renderer.getLineHeight(fontId))
//     lineGap    — 行间额外间距 (像素)
//   返回: endY (最后一行下边, 已扣除最后一行后多余的 lineGap); 调用方应再 + noteGap 衔接下一条 note。
static int drawNoteBlock(const GfxRenderer& renderer, const int fontId, const int x, int y, const char* text,
                         const int maxWidth, const int lineHeight, const int lineGap) {
  if (text == nullptr || *text == '\0') return y;
  std::string remaining = text;
  int curY = y;
  while (!remaining.empty()) {
    // 1) 找最长不超 maxWidth 的前缀
    int len = static_cast<int>(remaining.size());
    while (len > 0) {
      const int tw = renderer.getTextWidth(fontId, remaining.substr(0, len).c_str());
      if (tw <= maxWidth) break;
      --len;
    }
    // [2026-10-29 修复 中文乱码] UTF-8 字符边界回退(同 PhoneTransferActivity::drawNote):
    //   宽度循环按字节递减, 断点可能落在多字节字符内部(如 "的" = E7 9A 84 被切成两半),
    //   行尾/行首各剩半个字 → 各画出一个 .notdef 菱形乱码。
    //   这里把断点回退到下一字符的起始字节(lead byte), 保证每行都是完整字符。
    while (len > 0 && len < static_cast<int>(remaining.size()) &&
           (static_cast<unsigned char>(remaining[len]) & 0xC0) == 0x80) {
      --len;
    }
    if (len == 0) {
      // 单字符就超 maxWidth (字体 advance 异常), 至少画 1 字符后退出防止死循环
      len = 1;
    }
    // 2) 若仍有剩余, 在 [0,len) 内找最后一个空格作为断行点, 避免单词中间断开
    if (len < static_cast<int>(remaining.size())) {
      int lastSpace = -1;
      for (int i = 0; i < len; ++i) {
        if (remaining[i] == ' ') lastSpace = i;
      }
      if (lastSpace > 0) len = lastSpace;
    }
    // 3) 画本行 (左对齐于 x; x 已在调用方按 contentSidePadding+noteSidePadding 预留左 margin)
    const std::string line = remaining.substr(0, len);
    renderer.drawText(fontId, x, curY, line.c_str());
    // [2026-09-16 修复] 中文/日文行经 fallbackFontMap_ 改走 14pt CJK 字体, 其 advanceY 大于拉丁字号;
    //   用"实际绘制字号"的行高(取拉丁行高 lineHeight 与解析后字体的行高之大者)做行距,
    //   既消除中文行上下拥挤, 又保证英文(解析后仍是原字号)行高与改动前完全一致。
    const int resolvedLineH = renderer.getLineHeight(
        renderer.resolveTextFontId(fontId, line.c_str(), EpdFontFamily::REGULAR));
    const int lineH = (resolvedLineH > lineHeight) ? resolvedLineH : lineHeight;
    curY += lineH + lineGap;
    // 4) 跳过前导空格继续
    int next = len;
    while (next < static_cast<int>(remaining.size()) && remaining[next] == ' ') ++next;
    remaining = remaining.substr(next);
  }
  return curY - lineGap;  // 撤销最后一行后多余的 lineGap, 返回最后一行下边
}
}  // namespace

void CrossPointWebServerActivity::onEnter() {
  Activity::onEnter();

  // [导航记录 2026-09-20] 进入即记录当前界面路径, 供静默重启后恢复(见 main.cpp 路由块)。
  //   computerTransferEntry=true 表示"电脑传书"入口; 其它入口(热点/普通传书)暂未纳入本批次,
  //   沿用既有 reopnT=3/5 低堆重启逻辑, 后续按"实现其他静默重启地方"计划接入。
  if (computerTransferEntry) {
    recordNavigation(kNavComputerTransfer, -1);
  }

  // [2026-09-18 修复] 进入时【不】立即释放 _prevFb / 进入 baseless 全刷: 先渲染首帧(仍用 _prevFb
  //   作差分基准, 从上一屏平滑过渡、不闪)。首帧上屏时刻记 enterMs_, 由 loop() 延时
  //   kReleasePrevFbDelayMs 后才 releasePrevFrameBuffer()+setBaselessMode(true) 并起 Web 服务
  //   (见 loop() 的"首帧后释放"块)。此刻 _prevFb 仍完好。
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

  LOG_DBG("WEBACT", "Free heap at onEnter: %d bytes", ESP.getFreeHeap());

  // Reset state
  state = WebServerActivityState::MODE_SELECTION;
  networkMode = NetworkMode::JOIN_NETWORK;
  isApMode = false;
  connectedIP.clear();
  connectedSSID.clear();
  lastHandleClientTime = 0;
  // [2026-09-18 修复] 时序成员复位: 首帧未上屏、_prevFb 未释放、默认不延迟起 Web。
  enterMs_ = 0;
  prevFbReleased_ = false;
  pendingStartWeb_ = false;
  requestUpdate();

  // [2026-09-04] 从设置列表 → Transfer Methods → "Other Transfer Methods" 直接进入热点传书:
  //   跳过 NetworkModeSelectionActivity, 直接走 AP_STARTING + 首帧("Starting Hotspot...")。
  //   [2026-09-18 修复] 不再在此处直接 startAccessPoint(): 设 pendingStartWeb_=true, 等 loop()
  //   首帧后延迟释放 _prevFb 再起 AP + Web(保证 Web 拿到 52KB 堆)。
  //   startAsHotspot 优先于 autoConnectWifi (前者显式要求 AP, 后者显式要求 STA, 互斥语义)。
  //   renderServerRunning() 走 isApMode 分支 + startAsHotspot 子分支, 突出 SSID + 密码 + URL。
  if (startAsHotspot) {
    LOG_DBG("WEBACT", "Transfer Methods → Hotspot Transfer: skipping mode selection, defer AP start");
    networkMode = NetworkMode::CREATE_HOTSPOT;
    isApMode = true;
    state = WebServerActivityState::AP_STARTING;
    requestUpdate();
    pendingStartWeb_ = true;  // 首帧后由 loop() 释放 _prevFb 并调 startAccessPoint()
    return;
  }

  // 【CMD:WEB 自动连网路径】autoConnectWifi 由构造时置 true(来自 ActivityManager::goToFileTransfer(true))。
  //   直接读取已记录的 Wi-Fi 凭据连网并起 Web 服务, 跳过"网络模式选择"界面, 实现零触控起服务;
  //   若连网失败(无凭据 / AP 不在范围 / 超时), 退化为下方正常手动选择界面, 不影响日常使用。
  //   [2026-09-18 修复] 不再在此处直接 connectStoredWifiAndStartServer(): 先渲染首帧("Starting..."),
  //   设 pendingStartWeb_=true, 等 loop() 首帧后延迟释放 _prevFb 再连网起 Web。
  if (autoConnectWifi) {
    LOG_DBG("WEBACT", "CMD:WEB auto-connect requested; skipping mode selection, defer connect+web");
    state = WebServerActivityState::AP_STARTING;  // 首帧显示 "Starting..."(差分过渡)
    requestUpdate();
    pendingStartWeb_ = true;  // 首帧后由 loop() 释放 _prevFb 并调 connectStoredWifiAndStartServer()
    return;
  }

  // Launch network mode selection subactivity
  LOG_DBG("WEBACT", "Launching NetworkModeSelectionActivity...");
  startActivityForResult(std::make_unique<NetworkModeSelectionActivity>(renderer, mappedInput),
                         [this](const ActivityResult& result) {
                           if (result.isCancelled) {
                             onGoHome();
                           } else {
                             onNetworkModeSelected(std::get<NetworkModeResult>(result.data).mode);
                           }
                         });
}

void CrossPointWebServerActivity::onExit() {
  // [导航记录 2026-09-22 解耦] 离开本页时把 navPath 改写为调用方在构造时传入的"返回目标"
  //   (returnNavPath_ / returnListIndex_), 而非清空回主页 —— 解决"退出驱动的重启回错页"问题:
  //   本页 onExit 在 WiFi 已激活时会触发 silentRestart()(见下方 WiFi.getMode()!=WIFI_MODE_NULL 分支),
  //   若该重启回主页, 用户会丢失"从设置哪一项进来的"位置; 改写回上一个页面(设置列表)+ listIndex 后,
  //   路由块(main.cpp kNavSettings 分支)据此回到设置并定位到原来的项。
  //   不写死 kNavSettings: 由调用方(当前仅设置列表的 Computer Transfer 项)传入, 子页与父页彻底解耦。
  //   注意: 运行期低堆闸门(line ~455 silentRestart)在 onExit 之外触发, 彼时 navPath 仍为 onEnter 写的
  //   kNavComputerTransfer -> 仍正常重进本页(走 main.cpp kNavComputerTransfer 分支), 不受此处改写影响。
  recordNavigation(returnNavPath_, returnListIndex_);
  Activity::onExit();

  // [2026-11-24 传书页用内置简体字·退出恢复] 解除重载抑制 —— 回到首页/阅读器后, 若遇到
  //   flash 烘焙字盖不住的中文(书名/16pt 弹窗标题), CJK miss 钩子自动走【全量】路径重载
  //   SD 字体。此时 Web 服务已停, 堆是空的, 全量恢复安全。
  sdFontSystem.releaseForUiOnlyPage();

  LOG_DBG("WEBACT", "Free heap at onExit start: %d bytes", ESP.getFreeHeap());

  // [2026-10-09 对齐 Phone Transfer] 退出即标记后台连网 worker 取消: 若 connectTrampoline 仍在跑,
  //   见 cancelled 分支丢弃结果(连上也只延迟关射频), 不回调已销毁界面。worker 仅持有 connectCtx_ 共享指针,
  //   不引用 this, 故 Activity 销毁本身安全; 此处仅防结果回填竞态。
  if (connectCtx_) connectCtx_->cancelled = true;

  // [2026-09-22 修复] 退出 baseless 模式后必须立即确认能重建 52KB _prevFb 差分基准:
  //   setBaselessMode(false) 仅清标志不重建; 若堆已碎片化(largest<52KB)导致分配失败,
  //   立即 silentRestart() 整理堆碎片(与 ImageViewer 等 onExit 守卫一致, 避免永久全刷)。
  //   前置 recordNavigation(returnNavPath_, returnListIndex_) 已写好"返回父页"记录, 重启后落回父页。
  // [2026-11-08 黑基准差分] 先退出黑基模式再退出 baseless(顺序与 EPUB onExit 一致):
  //   setBlackBaseMode(false) 恢复驱动"prev==nullptr 写全白"的默认语义 —— 若遗漏, 后续
  //   baseless 全刷路径 prev 恒被跳过 0x10 写入, 控制器 old RAM 残留黑基准, 下个界面的
  //   全刷/差分基准全错(白底内容黑差分 → 大面积反向驱动)。随后的 ensurePrevFrameBuffer
  //   重建 + forceFullClearNext 全清在下屏完成白底重建, 与常规 baseless 退出路径一致。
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
    LOG_INF("WEBACT", "restored _prevFb on exit, forceFullClearNext armed");
  } else {
    LOG_ERR("WEBACT", "failed to restore _prevFb on exit (heap fragmented), silent restart");
    // [2026-10-20] 软重启前弹"正在跳转"toast...(与 VRCode 范式一致)。
    GUI.drawPopup(renderer, tr(STR_JUMPING));
    delay(1200);  // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏可见
    silentRestart();
    return;
  }
#endif
  serverRunningSinceMs_ = 0;
  // [2026-09-18 修复] 复位时序成员, 避免下次进入时残留"已释放/待起 Web"状态。
  enterMs_ = 0;
  prevFbReleased_ = false;
  pendingStartWeb_ = false;

  state = WebServerActivityState::SHUTTING_DOWN;
  stopDnsServer();
  MDNS.end();

  // Skip reboot if WiFi was never activated (e.g. user backed out of mode selection).
  if (WiFi.getMode() != WIFI_MODE_NULL) {
#ifdef FLASH_SOFT_DU
    // [2026-11-10 退出即回收(FLASH_SOFT_DU)] 用户指令"退出的时候回收该回收的内存, 不要有遗留":
    //   入口已改为静默重启(新堆起 Wi-Fi), 退出不再重启 —— 就地完整回收:
    //   WIFI_OFF 在 pioarduino 3.x 核心走 espWiFiStop(WiFiGeneric.cpp:357)→wifiLowLevelDeinit
    //   (:312)→esp_wifi_deinit + netif 销毁, 驱动内存整套归还堆; lwIP 地基为开机首次用网的
    //   一次性常驻(IDF 无公开拆栈 API), 属不可再收项。旧"重启整理堆"的动机(恢复 _prevFb 差分
    //   基准)在黑基常开下不存在(52KB 已退休)。断开连接 → 释放 AP/STA 配置 → 全套关停。
    if (isApMode) {
      WiFi.softAPdisconnect(true);  // 作用: 关闭 SoftAP 并清除 AP 配置, 释放 AP 侧 netif 资源
    } else {
      WiFi.disconnect(false);       // 作用: 断开 STA 连接(wlan 关联解除), 保持配置供下次快速连
    }
    delay(30);
    WiFi.mode(WIFI_OFF);            // 作用: 停射频 + espWiFiStop 整套回收(esp_wifi_deinit), 下次进入自动 re-init
#else
    // [2026-10-20] 软重启前弹"正在跳转"toast...(与 VRCode 范式一致)。
    //   [2026-11-10 注] 此重启路径仅无宏构建保留(恢复 _prevFb 差分基准); FLASH_SOFT_DU 走上方回收分支。
    GUI.drawPopup(renderer, tr(STR_JUMPING));
    delay(1200);  // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏可见
    silentRestart();
#endif
  }

  LOG_DBG("WEBACT", "Free heap at onExit end: %d bytes", ESP.getFreeHeap());
}

void CrossPointWebServerActivity::onNetworkModeSelected(const NetworkMode mode) {
  const char* modeName = tr(STR_JOIN_NETWORK);
  if (mode == NetworkMode::CONNECT_CALIBRE) {
    modeName = tr(STR_CONNECT_TO_CALIBRE);
  } else if (mode == NetworkMode::CREATE_HOTSPOT) {
    modeName = tr(STR_CREATE_HOTSPOT);
  }
  LOG_DBG("WEBACT", "Network mode selected: %s", modeName);

  networkMode = mode;
  isApMode = (mode == NetworkMode::CREATE_HOTSPOT);

  if (mode == NetworkMode::CONNECT_CALIBRE) {
    startActivityForResult(
        std::make_unique<CalibreConnectActivity>(renderer, mappedInput), [this](const ActivityResult& result) {
          state = WebServerActivityState::MODE_SELECTION;

          startActivityForResult(std::make_unique<NetworkModeSelectionActivity>(renderer, mappedInput),
                                 [this](const ActivityResult& result) {
                                   if (result.isCancelled) {
                                     onGoHome();
                                   } else {
                                     onNetworkModeSelected(std::get<NetworkModeResult>(result.data).mode);
                                   }
                                 });
        });
    return;
  }

  if (mode == NetworkMode::JOIN_NETWORK) {
    // STA mode - launch WiFi selection
    LOG_DBG("WEBACT", "Turning on WiFi (STA mode)...");
    WiFi.mode(WIFI_STA);

    state = WebServerActivityState::WIFI_SELECTION;
    LOG_DBG("WEBACT", "Launching WifiSelectionActivity...");
    startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                           [this](const ActivityResult& result) {
                             // 【2026-08-13】WifiSelectionActivity 退出时已 WiFi.mode(WIFI_OFF) 关射频, 这里重连后再起 WebServer。
                             bool ok = !result.isCancelled;
                             if (ok) {
                               const auto& wifi = std::get<WifiResult>(result.data);
                               connectedIP = wifi.ip;
                               connectedSSID = wifi.ssid;
                               ok = reconnectWifiFromWifiResult(wifi, "WEBACT");
                             }
                             onWifiSelectionComplete(ok);
                           });
  } else {
    // AP mode - start access point
    state = WebServerActivityState::AP_STARTING;
    requestUpdate();
    startAccessPoint();
  }
}

void CrossPointWebServerActivity::onWifiSelectionComplete(const bool connected) {
  LOG_DBG("WEBACT", "WifiSelectionActivity completed, connected=%d", connected);

  if (connected) {
    // Get connection info before exiting subactivity
    isApMode = false;

    // Start mDNS for hostname resolution
    restartMdns(AP_HOSTNAME, "WEBACT");

    // Start the web server
    startWebServer();
  } else {
    // User cancelled - go back to mode selection
    state = WebServerActivityState::MODE_SELECTION;

    startActivityForResult(std::make_unique<NetworkModeSelectionActivity>(renderer, mappedInput),
                           [this](const ActivityResult& result) {
                             if (result.isCancelled) {
                               onGoHome();
                             } else {
                               onNetworkModeSelected(std::get<NetworkModeResult>(result.data).mode);
                             }
                           });
  }
}

void CrossPointWebServerActivity::startAccessPoint() {
  LOG_DBG("WEBACT", "Starting Access Point mode...");
  LOG_DBG("WEBACT", "Free heap before AP start: %d bytes", ESP.getFreeHeap());

  // Configure and start the AP
  WiFi.mode(WIFI_AP);
  delay(100);

  // Start soft AP
  bool apStarted;
  if (AP_PASSWORD && strlen(AP_PASSWORD) >= 8) {
    apStarted = WiFi.softAP(AP_SSID, AP_PASSWORD, AP_CHANNEL, false, AP_MAX_CONNECTIONS);
  } else {
    // Open network (no password)
    apStarted = WiFi.softAP(AP_SSID, nullptr, AP_CHANNEL, false, AP_MAX_CONNECTIONS);
  }

  if (!apStarted) {
    LOG_ERR("WEBACT", "ERROR: Failed to start Access Point!");
    onGoHome();
    return;
  }

  delay(100);  // Wait for AP to fully initialize

  // Get AP IP address
  const IPAddress apIP = WiFi.softAPIP();
  char ipStr[16];
  snprintf(ipStr, sizeof(ipStr), "%d.%d.%d.%d", apIP[0], apIP[1], apIP[2], apIP[3]);
  connectedIP = ipStr;
  connectedSSID = AP_SSID;

  LOG_DBG("WEBACT", "Access Point started!");
  LOG_DBG("WEBACT", "SSID: %s", AP_SSID);
  LOG_DBG("WEBACT", "IP: %s", connectedIP.c_str());

  // Start mDNS for hostname resolution
  restartMdns(AP_HOSTNAME, "WEBACT");

  // Start DNS server for captive portal behavior
  // This redirects all DNS queries to our IP, making any domain typed resolve to us
  stopDnsServer();
  dnsServer = new DNSServer();
  dnsServer->setErrorReplyCode(DNSReplyCode::NoError);
  dnsServer->start(DNS_PORT, "*", apIP);
  LOG_DBG("WEBACT", "DNS server started for captive portal");

  LOG_DBG("WEBACT", "Free heap after AP start: %d bytes", ESP.getFreeHeap());

  // Start the web server
  startWebServer();
}

void CrossPointWebServerActivity::connectStoredWifiAndStartServer() {
  // 【作用】[2026-10-09 改为对齐 Phone Transfer 后台连网] CMD:WEB 自动连网入口(STA):
  //   主线程解析 WIFI_STORE 已存凭据, 有凭据则提交 TaskWorker 后台 pthread 跑阻塞连网(不冻主线程/不丢 log),
  //   连网结果由 loop() 的 harvestWifiConnect() 收割(成功→onWifiSelectionComplete 起 Web, 失败→WIFI_CONNECT_FAILED Retry)。
  //   不再于主线程直接 connectSavedWifiBlocking("WEBACT",20000) 阻塞 20s(旧实现冻主线程、期间无 log、易触发现象级卡死)。
  // 【入参】无(凭据由 WIFI_STORE 提供, 连接上下文由本函数新建并提交 worker)。
  // 【返回值】无(状态切换经 requestUpdate(); 连网结果经 connectCtx_ 回填后由 harvestWifiConnect 收割)。
  isApMode = false;
  networkMode = NetworkMode::JOIN_NETWORK;

  // [2026-09-10] 连网前先判定"是否有已存 Wi-Fi 配置": 无配置与"连网失败"是不同的失败态。
  //   主线程 WIFI_STORE.load()(NVS 安全) 再读 getCredentials() 是否为空:
  //     - 空 → 无配置: 进 WIFI_NO_CONFIG(显示"先配置再返回", 无确认键, 不跳 Wi-Fi 连接界面, 只能 Back);
  //     - 非空 → 有配置: 解析凭据交后台连网, 连不上进 WIFI_CONNECT_FAILED(确认键 Retry 可重试)。
  WIFI_STORE.load();
  const bool hasConfig = !WIFI_STORE.getCredentials().empty();
  if (!hasConfig) {
    LOG_ERR("WEBACT", "CMD:WEB auto-connect: no saved WiFi config; entering WIFI_NO_CONFIG");
    state = WebServerActivityState::WIFI_NO_CONFIG;
    requestUpdate();
    return;
  }

  // [2026-10-09 对齐 Phone Transfer resolveLastCredential] 主线程解析"最近一次 Wi-Fi"明文凭据:
  //   优先 lastSsid(findCredential), 退化取凭据列表首个(front); 解析不到(防御, 理论上 hasConfig 为真不会为空)→WIFI_NO_CONFIG。
  const std::string& lastSsid = WIFI_STORE.getLastConnectedSsid();
  const WifiCredential* cred = nullptr;
  if (!lastSsid.empty()) {
    cred = WIFI_STORE.findCredential(lastSsid);  // 优先用"上次连过的 SSID"
  }
  if (!cred) {
    const auto& all = WIFI_STORE.getCredentials();
    if (!all.empty()) cred = &all.front();  // 退而取凭据列表里第一个
  }
  if (!cred) {
    LOG_ERR("WEBACT", "CMD:WEB auto-connect: config present but credential unresolvable; WIFI_NO_CONFIG");
    state = WebServerActivityState::WIFI_NO_CONFIG;
    requestUpdate();
    return;
  }

  // [2026-10-09 对齐 Phone Transfer] 重试: 旧 connectCtx_ 可能仍被上一轮 worker 持有(共享指针),
  //   先标 cancelled 让其丢弃结果, 再换新 ctx_ 避免上一轮的旧结果覆盖新一轮状态。
  if (connectCtx_) connectCtx_->cancelled = true;
  connectCtx_ = std::make_shared<WebConnectCtx>();
  {
    std::lock_guard<std::mutex> lk(connectCtx_->mtx);
    connectCtx_->ready = false;
    connectCtx_->cancelled = false;
    connectCtx_->connected = false;
    connectCtx_->connectFailed = false;
    connectCtx_->ssid = cred->ssid;        // 明文凭据按值拷入 ctx, worker 只读
    connectCtx_->password = cred->password;
  }

  // [2026-09-18 修复] 进入"连接中"反馈: 仅当状态确有变化才 requestUpdate(),
  //   避免延迟入口(onEnter 已渲染过 "Starting..." 首帧)重复全刷同一文本(无变化却全刷)。
  if (state != WebServerActivityState::AP_STARTING) {
    state = WebServerActivityState::AP_STARTING;
    requestUpdate();
  }

  // 作用: wifiRequestActive() —— 标记"Wi-Fi 仍需开启", 取消任何待执行的延迟关闭(宽限期内重进不重连)。
  wifiRequestActive();

  // 作用: TaskWorker::instance().submit(fn) —— 把阻塞连网交常驻 pthread(fn 捕获堆上的 shared_ptr<WebConnectCtx>),
  //       绝不运行时 pthread_create(避免堆碎片 rc=12); 队列满则退回 WIFI_CONNECT_FAILED 兜底。
  //       主线程继续跑 loop()(渲染 "Connecting..."/收 log), 不再被 20s 阻塞冻住。
  auto* holder = new std::shared_ptr<WebConnectCtx>(connectCtx_);
  if (!TaskWorker::instance().submit(std::bind(&CrossPointWebServerActivity::connectTrampoline, holder))) {
    delete holder;
    LOG_ERR("WEBACT", "connect TaskWorker submit failed; fallback to WIFI_CONNECT_FAILED");
    state = WebServerActivityState::WIFI_CONNECT_FAILED;  // 排不进队列: 直接提示连接失败(可点确认键重试)
    requestUpdate();
  }
}

// ===========================================================================
// connectTrampoline —— [2026-10-09 对齐 Phone Transfer] 后台 pthread 连接(由 TaskWorker 调用)
// ===========================================================================
void* CrossPointWebServerActivity::connectTrampoline(void* arg) {
  // 作用: 接管堆上的 shared_ptr<WebConnectCtx>, 保证 ctx 在 worker 运行期间不被释放。
  std::unique_ptr<std::shared_ptr<WebConnectCtx>> holder(reinterpret_cast<std::shared_ptr<WebConnectCtx>*>(arg));
  std::shared_ptr<WebConnectCtx> ctx = std::move(*holder);

  // 作用: connectSavedWifiBlocking(ssid, password, tag, 20000) -> bool —— 重新拉起 STA 协议栈 →
  //       扫描确认 SSID 可见 → setAutoReconnect(false) → 非阻塞 begin → 阻塞轮询直到
  //       WL_CONNECTED 且拿到非 0 IP 或 20s 超时; 期间 delay(200)+yield()+resetTaskWatchdogIfSubscribed() 喂狗。
  //       凭据由主线程解析好传入, 本函数不读 SD/NVS。返回 true=已真正连上。
  const bool on = connectSavedWifiBlocking(ctx->ssid, ctx->password, "WEBACT", 20000);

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
// harvestWifiConnect —— [2026-10-09 对齐 Phone Transfer] 主线程收割后台连网结果(由 loop() 调用)
// ===========================================================================
void CrossPointWebServerActivity::harvestWifiConnect() {
  // 【作用】检测 connectCtx_->ready, 据 connected/connectFailed 切状态:
  //         成功 → 回填 IP/SSID 并 onWifiSelectionComplete(true) 起 Web(进 SERVER_RUNNING);
  //         失败 → WIFI_CONNECT_FAILED(确认键 Retry 可重试)。替代原"主线程直接阻塞 connectSavedWifiBlocking"。
  // 【入参】无(读 connectCtx_)。【返回值】无(状态切换经 requestUpdate())。
  std::shared_ptr<WebConnectCtx> ctx = connectCtx_;
  if (!ctx || !ctx->ready) return;  // 防御: 未就绪不应进本函数

  if (ctx->connected) {
    // 作用: 取连上后的 IP 与 SSID, 填给界面渲染与 mDNS/Web 服务使用。
    connectedIP = ctx->ip;
    connectedSSID = ctx->ssidOut;
    LOG_INF("WEBACT", "CMD:WEB auto-connected to '%s', ip=%s", connectedSSID.c_str(), connectedIP.c_str());
    // 作用: onWifiSelectionComplete(true) —— 内部 restartMdns(AP_HOSTNAME) + startWebServer(), 进入 SERVER_RUNNING。
    onWifiSelectionComplete(true);
  } else {
    LOG_ERR("WEBACT", "CMD:WEB auto-connect failed (config present); entering WIFI_CONNECT_FAILED (Retry available)");
    // [2026-09-10] 有配置但连网失败: 不再退化进手动 Wi-Fi 选择界面, 停在失败态,
    //   由 loop() 监听确认键触发 connectStoredWifiAndStartServer() 重试。
    state = WebServerActivityState::WIFI_CONNECT_FAILED;
    requestUpdate();
  }
}

void CrossPointWebServerActivity::startWebServer() {
  LOG_DBG("WEBACT", "Starting web server...");

  // [2026-09-18 修复] 起 Web 服务前确保 _prevFb 已释放(进入 baseless 全刷模式):
  //   释放后 WebServer/lwIP 才有 52KB 堆可用, 避免低堆分配失败静默重启。
  //   正常情况下 loop() 的"首帧后释放"块已先行释放并置 prevFbReleased_=true; 此处兜底覆盖
  //   手动选网/Retry 等"释放发生在首帧之前未完成"的路径。setBaselessMode 幂等, 重复调用无害。
  if (!prevFbReleased_) {
    prevFbReleased_ = true;
    display.setBaselessMode(true);
    // [2026-11-06 白刷→黑刷 + 参考手机传书] setWhiteFlashPeriod(0): 0 = baseless 分支每帧都
    //   走 LUT_GC 黑刷(白刷计数 ++count > 0 恒真), 彻底禁白闪 —— 与 PhoneTransferActivity
    //   onEnter 的 2026-11-06 修改完全同构。原 kWhiteFlashPeriodTransfer(=1000000) 语义是
    //   "几乎永不黑刷"(白刷计数永达不到周期), 现"所有白刷都改回黑刷"后废弃。
    //   内容没变的冗余推屏由 FreeInkDisplay 的哈希跳过拦截(不闪), 只有真实变化才黑刷一次。
    display.setWhiteFlashPeriod(0);
    // [2026-11-08 黑基准差分] 与 loop() 首帧后释放块同构: 兜底路径同样进黑基差分,
    //   保证无论从哪条路径起 Web, 推屏都是 DU 差分(无闪)而非每帧 GC 黑闪。
    display.setBlackBaseMode(true);
  }

  // [2026-09-15 优化] _prevFb 已在进入 baseless 全刷模式时释放(见上方兜底),
  //   不再用 fragBuffer_ 撑碎堆的 hack, 也不再低堆(<20KB)预检。检测改为"真正分配失败才重启"。
  //   本固件以 -fno-exceptions 编译: try/catch(bad_alloc) 无法编译, 且 new 失败会直接
  //   std::terminate(即原 abort), 无法被捕获。故改用 new(std::nothrow): 分配失败返回 nullptr
  //   (即"返回分配内存错误"), 判空后按入口写 type(4=Computer / 5=Other)到 NVS 静默重启,
  //   重启后 setup() 路由块按 type 重进对应传书页。覆盖一切分配失败, 不只 4KB。
  // Create the web server instance (nothrow: 失败返回 nullptr 而非抛异常)
  webServer.reset(new (std::nothrow) CrossPointWebServer());
  if (!webServer) {
    const uint8_t t = (autoConnectWifi || computerTransferEntry) ? 4 : 5;
    LOG_ERR("WEBACT", "web server allocation failed (nullptr) -> silent restart (type=%u)", t);
    NvsStore::instance().setReopenFile(t, "");  // type=4/5 = 重启后重进对应传书页
    silentRestart();                            // target=home + ESP.restart(), 不返回
    return;
  }
  webServer->begin();

  if (webServer->isRunning()) {
    state = WebServerActivityState::SERVER_RUNNING;
    LOG_DBG("WEBACT", "Web server started successfully");
    // [2026-09-14] 服务起来了 = 堆已恢复健康: 清零"传书低堆重启"预算(type=3/4/5 共用,
    //   只统计连续失败), 下次再低堆从 1 重新数, 不累积误伤。
    transferRestartBudgetReset();
    lastWifiBars = isApMode ? 0 : barsForRssi(WiFi.RSSI(), 0);

    // Force an immediate render since we're transitioning from a subactivity
    // that had its own rendering task. We need to make sure our display is shown.
    requestUpdate();
    // 记录服务启动时刻(Wi-Fi 健康检查用; _prevFb 此刻已由 loop 首帧后释放块或本函数开头兜底释放)。
    serverRunningSinceMs_ = millis();

    // [2026-09-20 诊断] 服务起来后实测 free / largest 连续块: 确认 _prevFb(52KB)释放后是否形成干净大块,
    //   还是被连网/起 Web 期间的小分配切碎(碎片→largest 远低于 free)。free - largest 的差即"碎片化浪费的堆"。
    //   heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) = 最大连续 8-bit DRAM 块(lwIP/pbuf 真正能拿到的),
    //   与 ESP.getFreeHeap()(累计空闲)对照, 二者差大 = 碎片化严重(对比 09-15「onEnter 立即释放」基线看是否 phase A 时序所致)。
    const size_t memDiagLargest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    LOG_DBG("WEBACT", "[MEM-DIAG] after web up: free=%d largest=%u fragmentedWaste=%d",
            ESP.getFreeHeap(), (unsigned)memDiagLargest,
            (int)(ESP.getFreeHeap() - (int)memDiagLargest));
  } else {
    LOG_ERR("WEBACT", "ERROR: Failed to start web server!");
    webServer.reset();
    // Go back on error
    onGoHome();
  }
}

void CrossPointWebServerActivity::loop() {
  // [2026-11-14 e39p1_touch] 返回(含底部 Exit/Back 提示词点击)统一提到 loop() 最前面消费:
  //   SERVER_RUNNING 的 HTTP 紧循环里有多次 mappedInput.update() + 末尾才查 Back,
  //   原先 tap 边沿在中途被清掉(根因见 MappedInputManager::update()), 三个传书入口
  //   点"返回"全部没反应。输入层已做边沿保护, 此处再提前一拍, 进紧循环前就响应。
  // 作用: wasPressed(Back) —— 物理返回键 / 左缘右滑返回手势 / 点提示词合成的 Back 三合一。
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    finish();  // 弹栈回设置页(launchOverSettings 垫在栈底); CMD:WEB 直接进的则回主页
    return;
  }

  // [2026-09-18 修复] _prevFb 的释放已改到"首帧渲染之后"(见下方"首帧后释放"块), 不再于 onEnter 立即释放;
  //   baseless 模式下 ensurePrevFrameBuffer() 永不重建 _prevFb, 故服务运行期 52KB 持续可用。

  // [2026-09-10] 自动连网失败的两类状态: 抢在 SERVER_RUNNING 处理之前短路。
  //   WIFI_CONNECT_FAILED —— 有凭据但连网失败: 确认键=Retry 可重试(重新读凭据连网); Back 退出。
  //   WIFI_NO_CONFIG      —— 无已存配置: 确认键不可见也不可用, 不进 Wi-Fi 连接界面, 仅 Back 退出。
  if (state == WebServerActivityState::WIFI_CONNECT_FAILED) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      connectStoredWifiAndStartServer();  // 重试: 重新读已存 Wi-Fi 凭据连网(失败仍回本状态, 可继续重试)
      return;
    }
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      finish();  // [2026-10-12] 由设置列表经 startActivityForResult 进入: finish() 弹栈回设置界面(CMD:WEB 自动启动路径则回主页)
      return;
    }
    return;
  }
  if (state == WebServerActivityState::WIFI_NO_CONFIG) {
    // 无配置态: 确认键不处理(屏底也未显示), 不跳 Wi-Fi 连接界面, 只响应 Back 退出。
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      finish();  // [2026-10-12] 弹栈回设置界面
      return;
    }
    return;
  }

  // [2026-10-09 对齐 Phone Transfer] AP_STARTING 期间后台 pthread 正在连网(不冻主线程):
  //   主线程在此收割 worker 结果, 成功→onWifiSelectionComplete 起 Web, 失败→WIFI_CONNECT_FAILED(Retry)。
  //   置于 prevFb 释放块之前: 首帧释放后 connectStoredWifiAndStartServer() 已 submit worker, 本块负责等结果回填。
  if (state == WebServerActivityState::AP_STARTING && connectCtx_ && connectCtx_->ready) {
    harvestWifiConnect();
    return;
  }

  // [2026-09-18 修复] 首帧后释放 _prevFb(参考 CloudBookDownloadActivity 范式, 但默认不空等):
  //   enterMs_ 由 render() 首次画出自家帧后置位; 首帧上屏(额外延时 kReleasePrevFbDelayMs, 默认 0 即立即)后
  //   releasePrevFrameBuffer()+setBaselessMode(true) 进入全刷模式, 并随之触发 web 链接
  //   (pendingStartWeb_ 标记的直接入口: startAsHotspot→startAccessPoint / autoConnectWifi→connectStoredWifiAndStartServer)。
  //   即"渲染首帧 → 释放 _prevFb → 起 Web 服务"的顺序, 保证 Web 拿到 52KB 堆、且从上一屏平滑差分过渡。
  if (!prevFbReleased_ && enterMs_ != 0 && (millis() - enterMs_) >= kReleasePrevFbDelayMs) {
    prevFbReleased_ = true;
    display.setBaselessMode(true);  // 释放 52KB _prevFb, 进入 baseless 全刷模式
    // [2026-11-06 白刷→黑刷 + 参考手机传书] setWhiteFlashPeriod(0): 每帧黑刷, 与上方
    //   startWebServer() 兜底分支同构(见该处注释)。内容不变的推屏由哈希跳过拦截不闪。
    display.setWhiteFlashPeriod(0);
    // [2026-11-08 黑基准差分] 参考手机传书用户指令"电脑传书改成黑基模式"(与 EPUB 阅读器
    //   同构): 控制器 old RAM(0x10) 建立帧写一次全黑, 此后恒黑不重写; 每帧只写新帧(0x13),
    //   LUT_DU 对比"黑 old vs 新帧"逐像素差分 → 内容更新只有变化像素翻转(~410ms),
    //   【不再每帧 GC 黑闪(~880ms)】。建立帧 = 0x10 写黑 + GC 强驱一次(~880ms, 黑闪一次
    //   之后消失); 哈希跳过拦截在黑基分支同样生效。必须在 setBaselessMode(true) 之后调用
    //   (本模式不使用 _prevFb, 前提是 _prevFb 已释放); 退出时 onExit 先 setBlackBaseMode(false)
    //   再 setBaselessMode(false)(顺序与 EPUB onExit 一致, 见下方)。
    display.setBlackBaseMode(true);
    if (pendingStartWeb_) {
      pendingStartWeb_ = false;
      if (startAsHotspot) {
        startAccessPoint();
      } else if (autoConnectWifi) {
        connectStoredWifiAndStartServer();
      }
    }
  }

  // [2026-09-04 任务3] 上传状态增量检测: 仅在 inProgress 翻转或新完成(lastCompleteAt 变化)时触发重绘,
  //   屏底实时刷新 "Uploading <filename>" / "Upload complete", 避免 e-ink 每帧全刷。
  if (webServer && webServer->isRunning()) {
    const auto up = webServer->getWsUploadStatus();
    if (up.inProgress != uploadWasInProgress_ || up.lastCompleteAt != uploadLastCompleteAt_) {
      // [2026-09-07 诊断 LOG] 真实打印当前 upload 状态, 用户实测可肉眼比对状态带是否该出现;
      //   之前只 requestUpdate() 但没有日志, 用户反馈"上传文件后未显示状态带"无法定位是数据层
      //   (webServer 端 inProgress 没设) 还是渲染层 (loop 检测/状态带代码) 问题。
      LOG_DBG("WEBACT", "UPSTATS flip: inProgress=%d->%d filename='%s' lastComplete='%s' (at=%lu -> %lu)",
              uploadWasInProgress_ ? 1 : 0, up.inProgress ? 1 : 0,
              up.filename.c_str(), up.lastCompleteName.c_str(),
              uploadLastCompleteAt_, up.lastCompleteAt);
      uploadWasInProgress_ = up.inProgress;
      uploadLastCompleteAt_ = up.lastCompleteAt;
      requestUpdate();
    }

    // [2026-11-06 移除白闪守卫(用户指令"界面不变化就不要刷新界面")] 原 2026-10-30 方案B: 静置每
    //   kIdleGhostGuardMs(2min) 强制 forceSoftClearNext()+requestUpdate() 清物理残影 —— 内容不变也白闪。
    //   移除原因: ①v2.8 起 LUT_SOFT 白刷已拉到 62 帧/~880ms, 每次白闪打扰感明显变大;
    //             ②上传翻转/RSSI 断连等真实变化仍会重绘, 传书过程本身有清洁机会。
    //   代价(已知): 长期静置不再有周期性清残影, 面板物理弛豫残影会缓慢累积, 回主页/下次全清时清除。
    //   回退方式: 恢复下方守卫块 + .h 的 kIdleGhostGuardMs/lastGhostGuardMs_(git 历史有完整注释)。
  }

  // Handle different states
  if (state == WebServerActivityState::SERVER_RUNNING) {
    // Handle DNS requests for captive portal (AP mode only)
    if (isApMode && dnsServer) {
      dnsServer->processNextRequest();
    }

    // STA mode: Monitor WiFi connection health
    if (!isApMode && webServer && webServer->isRunning()) {
      static unsigned long lastWifiCheck = 0;
      if (millis() - lastWifiCheck > 2000) {  // Check every 2 seconds
        lastWifiCheck = millis();
        const wl_status_t wifiStatus = WiFi.status();
        // Driver auto-reconnect handles retries; abandon (via onGoHome) only
        // after WIFI_ABANDON_MS, otherwise the activity freezes on a blip.
        bool repaint = false;
        if (wifiStatus != WL_CONNECTED) {
          if (consecutiveDisconnects == 0) {
            firstDisconnectAt = millis();
            repaint = true;
          }
          consecutiveDisconnects++;
          LOG_DBG("WEBACT", "WiFi not connected (status=%d, consecutive=%d, total=%lu ms)", wifiStatus,
                  consecutiveDisconnects, millis() - firstDisconnectAt);
          if (millis() - firstDisconnectAt > WIFI_ABANDON_MS) {
            LOG_DBG("WEBACT", "WiFi unavailable for >%lu s; returning to network selection", WIFI_ABANDON_MS / 1000UL);
            state = WebServerActivityState::SHUTTING_DOWN;
            onGoHome();
            return;
          }
        } else {
          if (consecutiveDisconnects > 0) {
            LOG_DBG("WEBACT", "WiFi recovered after %d failed checks (%lu ms)", consecutiveDisconnects,
                    millis() - firstDisconnectAt);
            repaint = true;
          }
          consecutiveDisconnects = 0;
          firstDisconnectAt = 0;
          // [2026-09-16 修复] 取消 Wi-Fi 信号格(信号强度)的周期性更新: baseless 全刷模式下任何
          //   requestUpdate() 都是整屏全刷, 而 RSSI 在边界附近抖动会让信号格反复跳变 → 周期全刷
          //   (日志里周期出现的 "Weak WiFi signal: -84 dBm" 即此 RSSI 抖动, 现已一并移除)。
          //   信号格仅作指示, 稳定传输时无需刷新; 首帧已按连接时 RSSI 绘制静态信号格, 保留即可。
          //   断连(真正状态变化)仍会走上方 consecutiveDisconnects 分支重绘。
        }
        if (repaint) requestUpdate();
      }
    }

    // Handle web server requests - maximize throughput with watchdog safety
    if (webServer && webServer->isRunning()) {
      const unsigned long timeSinceLastHandleClient = millis() - lastHandleClientTime;

      // Log if there's a significant gap between handleClient calls (>100ms)
      if (lastHandleClientTime > 0 && timeSinceLastHandleClient > 100) {
        LOG_DBG("WEBACT", "WARNING: %lu ms gap since last handleClient", timeSinceLastHandleClient);
      }

      // Reset watchdog BEFORE processing - HTTP header parsing can be slow
      resetTaskWatchdogIfSubscribed();

      // Process HTTP requests in tight loop for maximum throughput
      // More iterations = more data processed per main loop cycle
      constexpr int MAX_ITERATIONS = 500;
      for (int i = 0; i < MAX_ITERATIONS && webServer->isRunning(); i++) {
        webServer->handleClient();
        // Reset watchdog every 32 iterations
        if ((i & 0x1F) == 0x1F) {
          resetTaskWatchdogIfSubscribed();
        }
        // Yield and check for exit button every 64 iterations
        if ((i & 0x3F) == 0x3F) {
          yield();
          // Force trigger an update of which buttons are being pressed so be have accurate state
          // for back button checking
          mappedInput.update();
          // Check for exit button inside loop for responsiveness
          if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
            finish();  // [2026-10-12] 服务运行中按 Back: 弹栈回设置界面
            return;
          }
        }
      }
      lastHandleClientTime = millis();
    }

    // Handle exit on Back button (also check outside loop)
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      finish();  // [2026-10-12] 服务运行中按 Back: 弹栈回设置界面
      return;
    }
  }
}

void CrossPointWebServerActivity::render(RenderLock&&) {
  // [2026-11-09 撤销状态切换 GC] 原方案 A(state 变化 arm forceFullClearNext)已撤销: 实机验证
  //   GC 结果虽干净但闪屏过程呈"乱码状"(黑基下 GC 各组按 old-vs-new 选组, old RAM 黑基准
  //   内容决定组分配, 与用户熟悉的白基准黑刷观感完全不同), 且用户预期是 EPUB 式无闪差分。
  //   真根因是"空闲 5s 断屏 → RST 唤醒把 0x10 黑基准清掉"(见 FreeInkDisplay 黑基分支
  //   2026-11-09 注释与 main.cpp screenPowerOff 门控), 由 display 层 + 电源层修复, 本页
  //   推屏全部回归 EPUB 同款: 建立帧一次 GC + 常规帧 DU 差分无闪。
  // Only render our own UI when server is running
  // Subactivities handle their own rendering
  if (state == WebServerActivityState::SERVER_RUNNING || state == WebServerActivityState::AP_STARTING) {
    renderer.clearScreen();
    const auto& metrics = UITheme::getInstance().getMetrics();
    const auto pageWidth = renderer.getScreenWidth();
    const auto pageHeight = renderer.getScreenHeight();

    // [2026-09-04] 头部根据入口标记选择标题:
    //   AP + startAsHotspot=true → STR_HOTSPOT_TRANSFER ("Hotspot Transfer")
    //   AP + 其他入口 → STR_HOTSPOT_MODE    ("Hotspot Mode")
    //   STA + computerTransferEntry=true → STR_COMPUTER_TRANSFER ("Computer Transfer")
    //   STA + 其他入口 → STR_FILE_TRANSFER ("File Transfer")
    //   集中到 renderHeaderText_() 一处, render() 与 renderServerRunning() 共用。
    // [2026-09-14] 热点传输入口(startAsHotspot)改为图2文字说明布局:
    //   由 renderHotspotTransferRunning() 自绘居中标题"已启动热点", 故此处不画统一 header/subHeader。
    const bool hotspotTransferLayout = (state == WebServerActivityState::SERVER_RUNNING && startAsHotspot);
    if (!hotspotTransferLayout) {
      GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, renderHeaderText_(), nullptr);
    }

    if (state == WebServerActivityState::SERVER_RUNNING) {
      if (!hotspotTransferLayout) {
        GUI.drawSubHeader(renderer, Rect{0, metrics.topPadding + metrics.headerHeight, pageWidth, metrics.tabBarHeight},
                          connectedSSID.c_str());
      }
      renderServerRunning();
    } else {
      const auto height = renderer.getLineHeight(UI_12_FONT_ID);
      const auto top = (pageHeight - height) / 2;
      // [2026-09-18 修复] AP_STARTING 阶段文案按入口区分:
      //   - autoConnectWifi(电脑传书 / CMD:WEB 自动连网, STA 模式): 显示 "正在连接 Wi-Fi..."
      //     (STR_CONNECTING_WIFI)。此前误用 STR_STARTING_HOTSPOT("Starting Hotspot..."),
      //     与 STA 连网语义不符, 用户反馈"打开电脑传书显示的是打开热点"。
      //   - 其余(真热点 / 设置→Other Transfer Methods 热点传书, startAsHotspot): 保留
      //     "Starting Hotspot..."。头部仍由 renderHeaderText_() 区分 Computer Transfer /
      //     Hotspot Transfer 等, 正文只纠 STA 这一支。
      const char* startingText = autoConnectWifi ? tr(STR_CONNECTING_WIFI) : tr(STR_STARTING_HOTSPOT);
      // [2026-10-09] Connecting 文字字号对齐 Phone Transfer(PhoneTransferActivity.cpp 用 UI_12_FONT_ID),
      //   旧 10pt(UI_10) 偏小, 与兄弟传书页不一致, 现统一为 UI_12_FONT_ID。
      renderer.drawCenteredText(UI_12_FONT_ID, top, startingText);
    }
    renderer.displayBuffer();
    // [2026-09-18 修复] 记录首帧上屏时刻(仅置一次): loop() 据此(首帧上屏后, 额外延时 kReleasePrevFbDelayMs=0 即立即)才释放 _prevFb。
    if (enterMs_ == 0) enterMs_ = millis();
  } else if (state == WebServerActivityState::WIFI_CONNECT_FAILED ||
             state == WebServerActivityState::WIFI_NO_CONFIG) {
    // [2026-09-10] 自动连网失败的两类状态: 失败态(确认键 Retry 可重试) / 无配置态(无确认键, 不跳 Wi-Fi 连接界面)。
    renderWifiError();
  }
}

// ===========================================================================
// renderWifiError —— [2026-09-10] 自动连网失败的两类状态渲染
// ---------------------------------------------------------------------------
// 【作用】Wi-Fi 自动连网(CMD:WEB / autoConnectWifi)失败后的提示屏, 取代原"退化进手动 Wi-Fi 选择界面"。
//   分两种:
//     WIFI_CONNECT_FAILED —— 有凭据但连网失败: 居中提示 "Wi-Fi connection failed.",
//                            屏底按钮提示 确认键=Retry(可用, 由 loop() 监听重试);
//     WIFI_NO_CONFIG      —— 无已存 Wi-Fi 配置: 居中提示 "configure first then return" 三行,
//                            确认键留空(不显示也不可用), 不进入 Wi-Fi 连接界面, 仅 Back 退出。
//   调用方 render() 在这两个状态下调用本函数; 本函数自带 clearScreen + displayBuffer。
// 【入参】无(读 this: state / connectedSSID)。
// 【返回值】无(直接绘制到 renderer)。
// ===========================================================================
void CrossPointWebServerActivity::renderWifiError() {
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  // 头部沿用 STA 模式标题(File Transfer / Computer Transfer), 与自动连网入口语义一致。
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, renderHeaderText_(), nullptr);

  // 按状态选提示文案(多行居中): 失败态单行, 无配置态三行。
  const char* lines[3] = {nullptr, nullptr, nullptr};
  int nLines = 0;
  if (state == WebServerActivityState::WIFI_NO_CONFIG) {
    lines[nLines++] = tr(STR_WIFI_NOT_CONFIGURED);
    lines[nLines++] = tr(STR_CONFIGURE_WIFI_IN_SETTINGS);
    // [2026-10-28 修复] 第三行原为硬编码英文字面量 "then return to this page.",
    //   从不经过 tr(), 导致中文等非英文界面这里仍显示英文(用户截图反馈: 电脑传输页
    //   "请先在设置中配置 Wi-Fi," 下一行还是英文)。整句在 i18n 里被逗号拆成两半:
    //   前半 = STR_CONFIGURE_WIFI_IN_SETTINGS, 后半改用新增键 STR_CONFIGURE_WIFI_RETURN_HINT
    //   (定义见 lib/I18n/translations/english.yaml 与 chinese.yaml; [2026-11-16] 翻译文件现仅剩这两份)。
    // 副作用(正向): 修正后本行含中日文字符, 会经 GfxRenderer::resolveTextFontId 转到 14pt CJK
    //   回退字体 —— 与上面两行同字号; 此前它是纯拉丁文, 保持 UI_12(12pt) 粗体, 三行里独一份"更小"。
    lines[nLines++] = tr(STR_CONFIGURE_WIFI_RETURN_HINT);
  } else {
    lines[nLines++] = tr(STR_WIFI_CONN_FAILED);
  }

  const int fontId = UI_12_FONT_ID;
  const int lineH = renderer.getLineHeight(fontId);
  const int lineGap = 6;
  const int blockH = nLines * lineH + (nLines - 1) * lineGap;
  // 在 header 下、按钮提示带上方的区域里垂直居中。
  const int availTop = metrics.topPadding + metrics.headerHeight + metrics.tabBarHeight;
  const int availBottom = pageHeight - metrics.buttonHintsHeight;
  int y = availTop + ((availBottom - availTop - blockH) / 2);
  if (y < availTop) y = availTop + 4;
  for (int i = 0; i < nLines; ++i) {
    renderer.drawCenteredText(fontId, y, lines[i], true, EpdFontFamily::BOLD);
    y += lineH + lineGap;
  }

  // 按钮提示: 失败态确认键显示 Retry; 无配置态确认键留空(不显示也不可用, 不跳 Wi-Fi 连接界面)。
  const char* confirmLabel = (state == WebServerActivityState::WIFI_NO_CONFIG) ? "" : tr(STR_RETRY);
  const auto labels = mappedInput.mapLabels(tr(STR_EXIT), confirmLabel, "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}

// 【作用】根据 isApMode + computerTransferEntry + startAsHotspot 三个标记决定头部标题文本。
//   集中在一处避免 render() / renderServerRunning() 两处分叉。
// 【入参】无(读 this 的成员)。【返回值】const char* —— tr(STR_*) 返回的字面量。
const char* CrossPointWebServerActivity::renderHeaderText_() const {
  if (isApMode) {
    // AP 模式: 设置→Transfer Methods→Other Transfer Methods 入口用 "Hotspot Transfer";
    //   其他入口(NetworkModeSelectionActivity 选 CREATE_HOTSPOT / OtherTransferActivity Confirm)
    //   维持原有 "Hotspot Mode"。
    return startAsHotspot ? tr(STR_HOTSPOT_TRANSFER) : tr(STR_HOTSPOT_MODE);
  }
  // STA 模式: 设置→Transfer Methods→Computer Transfer 入口用 "Computer Transfer";
  //   其他入口(CMD:WEB / NetworkModeSelectionActivity 选 JOIN_NETWORK)维持原有 "File Transfer"。
  return computerTransferEntry ? tr(STR_COMPUTER_TRANSFER) : tr(STR_FILE_TRANSFER);
}

void CrossPointWebServerActivity::renderServerRunning() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  // [2026-09-14] 热点传输入口(startAsHotspot)走独立图2文字说明布局,
  //   由 renderHotspotTransferRunning() 自绘居中标题, 此处不画统一 header/subHeader。
  if (!startAsHotspot) {
    GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, renderHeaderText_(), nullptr);
    GUI.drawSubHeader(renderer, Rect{0, metrics.topPadding + metrics.headerHeight, pageWidth, metrics.tabBarHeight},
                      connectedSSID.c_str());
  }

  if (!isApMode) {
    renderWifiIndicator(metrics.topPadding + metrics.headerHeight);
  }

  int startY = metrics.topPadding + metrics.headerHeight + metrics.tabBarHeight + metrics.verticalSpacing * 2;
  int height10 = renderer.getLineHeight(UI_12_FONT_ID);
  if (isApMode) {
    // [2026-09-04] 设置→Transfer Methods→Other Transfer Methods 入口的 AP 内容布局:
    //   突出 SSID + 密码 + URL, 一张 WiFi 配置 QR(扫码即可自动连入热点), 弱化原"双 QR 大块"。
    // [2026-09-14] 热点传输入口进一步改为图2纯文字说明布局(带 TF 卡传书), 功能(AP/Web/DNS/mDNS)不变。
    if (startAsHotspot) {
      renderHotspotTransferRunning();
    } else {
      // AP mode display (保留原行为: NetworkModeSelectionActivity 选 CREATE_HOTSPOT / OtherTransferActivity Confirm 入口)
      renderer.drawText(UI_12_FONT_ID, metrics.contentSidePadding, startY, tr(STR_CONNECT_WIFI_HINT), true,
                        EpdFontFamily::BOLD);
      startY += height10 + metrics.verticalSpacing * 2;

      // Show QR code for Wifi
      // follows spec at https://github.com/zxing/zxing/wiki/Barcode-Contents#wi-fi-network-config-android-ios-11
      const std::string wifiConfig = std::string("WIFI:T:nopass;S:") + connectedSSID + ";;";
      const Rect qrBoundsWifi(metrics.contentSidePadding, startY, QR_CODE_WIDTH, QR_CODE_HEIGHT);
      QrUtils::drawQrCode(renderer, qrBoundsWifi, wifiConfig);

      // Show network name
      renderer.drawText(UI_12_FONT_ID, metrics.contentSidePadding + QR_CODE_WIDTH + metrics.verticalSpacing,
                        startY + 80, connectedSSID.c_str());

      startY += QR_CODE_HEIGHT + 2 * metrics.verticalSpacing;

      // Show primary URL (hostname)
      renderer.drawText(UI_12_FONT_ID, metrics.contentSidePadding, startY, tr(STR_OPEN_URL_HINT), true,
                        EpdFontFamily::BOLD);
      startY += height10 + metrics.verticalSpacing * 2;

      std::string hostnameUrl = std::string("http://") + AP_HOSTNAME + ".local/";
      std::string ipUrl = tr(STR_OR_HTTP_PREFIX) + connectedIP + "/";

      // Show QR code for URL
      const Rect qrBoundsUrl(metrics.contentSidePadding, startY, QR_CODE_WIDTH, QR_CODE_HEIGHT);
      QrUtils::drawQrCode(renderer, qrBoundsUrl, hostnameUrl);

      // Show IP address as fallback
      renderer.drawText(UI_12_FONT_ID, metrics.contentSidePadding + QR_CODE_WIDTH + metrics.verticalSpacing,
                        startY + 80, hostnameUrl.c_str());
      renderer.drawText(UI_12_FONT_ID, metrics.contentSidePadding + QR_CODE_WIDTH + metrics.verticalSpacing,
                        startY + 100, ipUrl.c_str());
    }
  } else {
    // STA mode display — text-only layout per user screenshot 2026-08-24
    startY += metrics.verticalSpacing * 2;
    startY -= 30;  // [2026-09-15 Request M] 整体往上移动 30px(仅 STA 分支, 不影响 AP 布局)

    const int height12 = renderer.getLineHeight(UI_12_FONT_ID);

    // [2026-09-16 修复] 中文文案经 fallbackFontMap_ 改走 14pt CJK 字体, 其 advanceY 大于拉丁字号;
    //   若仍用拉丁行高做行距, 中文行(如"在浏览器中访问以下网址"、注意事项)会上下拥挤, 连带 URL 块整体发挤
    //   (用户反馈"IP 与 http://ai-reader.local/ 挤在一起")。取"实际绘制字号"的行高: CJK 用 CJK 14pt 行高,
    //   拉丁用原字号行高 → 英文布局完全不变, 仅中文放宽行距。
    //   [2026-10-26] 日文已移除, CJK 语言只剩 ZH, 原 JP 分支删除。
    const Language curLang = I18n::getInstance().getLanguage();
    const bool isCjkLang = (curLang == Language::ZH);
    auto effLineH = [&](const int hostFontId) -> int {
      if (!isCjkLang) return renderer.getLineHeight(hostFontId);
      return renderer.getLineHeight(NOTOSANSSC_UI_14_FONT_ID);
    };

    // [2026-09-15 Request M] 已移除顶部 "已连接xxx" 提示(原 [1/5] wifiStatusLine 块):
    //   当前 Wi-Fi 名由 subHeader(connectedSSID) 在顶部展示, 无需在此重复, 故删除该块。

    // [2/5] "1. Visit this URL in your browser:" + 居中 URL (取代原 QR+URL 块, 与截图一致)
    //   原 QR 码被移除: 截图只展示文本, 且 PC 浏览器扫码不便, 直接打字打开 URL 体验更顺。
    // [2026-09-04 任务4] 电脑传输: 帧内存(_prevFb)回收完成前显示 "Loading...",
    //   回收后才显示 http 域名, 避免内存未回收时浏览器就访问 / 导致 filemanager 分配失败(low-heap 兜底)。
    if (!display.isBaselessMode()) {
      renderer.drawCenteredText(UI_12_FONT_ID, startY, tr(STR_LOADING), true);
      startY += height10 + 10;  // [2026-09-15 Request M] 段落间距统一为 10
    } else {
      renderer.drawCenteredText(UI_12_FONT_ID, startY, tr(STR_WEB_STA_OPEN_URL), true, EpdFontFamily::BOLD);
      startY += effLineH(UI_12_FONT_ID) + 4;
      // [2026-09-16] 固定主机名(优先): mDNS 已广播 AP_HOSTNAME(.local), 浏览器直输即可, 不再跳动 IP
      std::string webInfo = std::string("http://") + AP_HOSTNAME + ".local/";
      renderer.drawCenteredText(UI_12_FONT_ID, startY, webInfo.c_str(), true);  // [2026-09-15 Request M] http 地址字号 UI_10 -> UI_12 调高
      startY += effLineH(UI_12_FONT_ID) + 4;
      // IP 兜底: 部分浏览器/网络不支持 mDNS .local 时仍可直连
      std::string ipInfo = std::string("http://") + connectedIP + "/";
      renderer.drawCenteredText(UI_12_FONT_ID, startY, ipInfo.c_str());  // [2026-09-15 Request M] IP 兜底字号 SMALL -> UI_10 调高
      startY += effLineH(UI_12_FONT_ID) + 10;  // [2026-09-15 Request M] 段落间距统一为 10
    }

    // [3/5] Notes: 段头 (粗体左对齐, 与下方编号提示拉开层级; 用户 2026-08-31 要求 Note 区域整体靠左 + 字号调大)
    //   noteLeftX = contentSidePadding(20) + noteSidePadding(6) = 26, 即左 margin 26px;
    //   noteMaxWidth = pageWidth - noteLeftX - noteSidePadding = 552 - 26 - 6 = 520, 右侧再留 6px buffer 防字体 advance 异常。
    constexpr int noteSidePadding = 6;  // 在 metrics.contentSidePadding(20) 外再额外 6px buffer, 防字体 advance 异常越界
    constexpr int noteLineGap = 2;
    constexpr int noteGap = 10;  // [2026-09-15 Request M] 段落间距统一为 10(原 4)
    const int noteLeftX = metrics.contentSidePadding + noteSidePadding;            // 26
    const int noteMaxWidth = pageWidth - noteLeftX - noteSidePadding;              // 520
    renderer.drawText(UI_12_FONT_ID, noteLeftX, startY, tr(STR_WEB_STA_NOTES_HEADER), true, EpdFontFamily::BOLD);
    startY += effLineH(UI_12_FONT_ID) + 10;  // [2026-09-15 Request M] 段落间距统一为 10(原 +4)

    // [4/5] Notes 1-4 分点布局 + 左对齐 + 自动换行 + 字号调大(UI_10 -> UI_12)
    //   每条从 noteLeftX 起、按 noteMaxWidth 自动换行, 左侧留 26px margin, 不会越出 pageWidth 边界。
    //   行内 lineGap 2px, note 间 noteGap 4px, 总高度线性累加可控 (e39p1 Portrait 逻辑 768, Notes 块远小于屏高)。
    auto drawNote = [&](const char* text) {
      startY = drawNoteBlock(renderer, UI_12_FONT_ID, noteLeftX, startY, text, noteMaxWidth, height12, noteLineGap);
      startY += noteGap;
    };
    drawNote(tr(STR_WEB_STA_NOTE_1));
    drawNote(tr(STR_WEB_STA_NOTE_2));
    drawNote(tr(STR_WEB_STA_NOTE_3));
    // [5/5] Note 4 (含动态 IP; 通过 prefix + IP + suffix 拼接, 避开 tr() 不支持 printf 占位)
    // std::string note4 = std::string(tr(STR_WEB_STA_NOTE_4_PREFIX)) + connectedIP + tr(STR_WEB_STA_NOTE_4_SUFFIX);
    // drawNote(note4.c_str());
    startY -= noteGap;  // 撤销最后一条 note 后的多余 noteGap, 与 button hints 衔接
  }

  // [2026-09-04 任务3] 屏底上传状态带: 在 ButtonHints 之上画一行
  //   "Uploading <filename>"(上传中) 或 "Upload complete"(完成后) 或 "Ready"(idle)。
  //   【2026-09-07】加 idle 分支: 让状态带区域任何时候都有一行, 方便用户确认"状态带到底有没有画上屏"
  //   (之前仅当 inProgress/lastCompleteName 有值时才画, idle 状态一片空白, 难以分辨"画了但看不见" vs "没画")。
  if (webServer && webServer->isRunning()) {
    const auto up = webServer->getWsUploadStatus();
    const int statusFont = UI_12_FONT_ID;
    const int statusLineH = renderer.getLineHeight(statusFont);
    const int statusY = pageHeight - metrics.buttonHintsHeight - statusLineH - 2;  // 2px 间隙, 紧贴 button hints 上方
    if (up.inProgress) {
      // 截断文件名, 使 "Uploading <name>" 不超出屏宽(左右各留 contentSidePadding buffer)
      const std::string prefix = std::string(tr(STR_UPLOADING_PREFIX)) + " ";
      const std::string ellipsis = "...";
      const int maxW = pageWidth - 2 * metrics.contentSidePadding;
      std::string name = up.filename;
      std::string label;
      if (renderer.getTextWidth(statusFont, (prefix + name).c_str()) <= maxW) {
        label = prefix + name;
      } else {
        while (!name.empty()) {
          std::string cand = prefix + name + ellipsis;
          if (renderer.getTextWidth(statusFont, cand.c_str()) <= maxW) { label = cand; break; }
          name.pop_back();
        }
        if (label.empty()) label = prefix + ellipsis;
      }
      renderer.drawCenteredText(statusFont, statusY, label.c_str(), true);
    } else if (!up.lastCompleteName.empty()) {
      // [2026-09-18 修复] 上传完成态: 此前误画 STR_READY_FOR_UPLOAD("Ready for upload"),
      //   导致"全刷闪一下但文字没变"(无变化却全刷, 违 Change 3), 用户感知"提示不会刷新"。
      //   现改为 STR_UPLOAD_COMPLETE("Upload complete"), 完成时才真正改变状态带文字。
      renderer.drawCenteredText(statusFont, statusY, tr(STR_UPLOAD_COMPLETE), true);
    } else {
      // idle 分支: 状态带区域显示 "Ready for upload", 帮用户确认渲染路径生效
      renderer.drawCenteredText(statusFont, statusY, tr(STR_READY_FOR_UPLOAD), true);
    }
  }

  const auto labels = mappedInput.mapLabels(tr(STR_EXIT), "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

// ===========================================================================
// renderHotspotTransferRunning —— 设置→Transfer Methods→Other Transfer Methods 入口的 AP 内容
// ---------------------------------------------------------------------------
// 【作用】2026-09-14 按用户图2样张改为纯文字说明布局:
//        顶部居中标题 "已启动热点" + WiFi 传书步骤(含动态 SSID/密码/IP) + TF 卡传书步骤。
//        不显示二维码, 不显示原 "热点 SSID/密码" 独立信息块(这些信息已融进步骤1/2)。
//        功能(AP/Web/DNS/mDNS/上传)完全不变, 仅渲染路径调整。
//        渲染由调用方 renderServerRunning() 在 isApMode && startAsHotspot 分支调用;
//        调用前 header / subHeader 已被 render()/renderServerRunning() 跳过, 本函数
//        自绘标题与正文。底部 upload status / button hints 仍由 renderServerRunning() 统一画。
// 【入参】无(读 this: connectedSSID / connectedIP / AP_PASSWORD 常量)。
// 【返回值】无(直接绘制到 renderer)。
// ===========================================================================
void CrossPointWebServerActivity::renderHotspotTransferRunning() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const int height12 = renderer.getLineHeight(UI_12_FONT_ID);
  const int height10 = renderer.getLineHeight(UI_12_FONT_ID);

  // 图2: 顶部居中标题 "已启动热点"
  int y = metrics.topPadding + metrics.verticalSpacing;
  renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_HOTSPOT_STARTED), true, EpdFontFamily::BOLD);
  y += height12 + metrics.verticalSpacing * 2;

  // Notes 区域参数(复用 STA 模式 drawNoteBlock 约定):
  //   noteLeftX 给内容两侧各留 noteSidePadding buffer, 避免中文字体 advance 异常越界。
  constexpr int noteSidePadding = 6;
  constexpr int noteLineGap = 2;
  constexpr int noteGap = 4;
  constexpr int sectionGap = 16;  // WiFi 区与 TF 卡区之间的段落间距
  const int noteLeftX = metrics.contentSidePadding + noteSidePadding;
  const int noteMaxWidth = pageWidth - noteLeftX - noteSidePadding;

  auto drawNote = [&](const char* text) {
    y = drawNoteBlock(renderer, UI_12_FONT_ID, noteLeftX, y, text, noteMaxWidth, height10, noteLineGap);
    y += noteGap;
  };

  // ── 1) WiFi 传书区 ─────────────────────────────────────────────────
  renderer.drawText(UI_12_FONT_ID, noteLeftX, y, tr(STR_WIFI_TRANSFER_TITLE), true, EpdFontFamily::BOLD);
  y += height12 + 4;

  drawNote(tr(STR_WIFI_TRANSFER_STEPS_HINT));

  // 步骤1: 动态插入当前热点名(保持原值, 不按图2硬编码 'E-Paper')
  const std::string step1 = std::string(tr(STR_WIFI_TRANSFER_STEP_1_PREFIX)) + connectedSSID +
                            tr(STR_WIFI_TRANSFER_STEP_1_SUFFIX);
  drawNote(step1.c_str());

  // 步骤2: 动态插入 AP 密码
  const std::string step2 = std::string(tr(STR_WIFI_TRANSFER_STEP_2_PREFIX)) + AP_PASSWORD +
                            tr(STR_WIFI_TRANSFER_STEP_2_SUFFIX);
  drawNote(step2.c_str());

  // 步骤3: 动态插入 IP 地址
  const std::string step3 = std::string(tr(STR_WIFI_TRANSFER_STEP_3_PREFIX)) + connectedIP;
  drawNote(step3.c_str());

  // 步骤4
  drawNote(tr(STR_WIFI_TRANSFER_STEP_4));

  y -= noteGap;            // 撤销最后一条 note 后多余的 noteGap
  y += sectionGap;         // WiFi 区 与 TF 卡区 的段落间距

  // ── 2) TF 卡传书区 ─────────────────────────────────────────────────
  //   用户明确要求: 1)"阅读器右下角" → 改为 "阅读器上方"。
  renderer.drawText(UI_12_FONT_ID, noteLeftX, y, tr(STR_TF_TRANSFER_TITLE), true, EpdFontFamily::BOLD);
  y += height12 + 4;

  drawNote(tr(STR_TF_TRANSFER_STEP_1));
  drawNote(tr(STR_TF_TRANSFER_STEP_2));
}

void CrossPointWebServerActivity::renderWifiIndicator(int subHeaderTop) const {
  constexpr int BAR_COUNT = 4;
  constexpr int BAR_WIDTH = 4;
  constexpr int BAR_GAP = 2;
  constexpr int ICON_HEIGHT = 14;
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int iconWidth = BAR_COUNT * BAR_WIDTH + (BAR_COUNT - 1) * BAR_GAP;
  const int iconRight = renderer.getScreenWidth() - metrics.contentSidePadding;
  const int iconLeft = iconRight - iconWidth;
  const int iconBottom = subHeaderTop + metrics.tabBarHeight - metrics.verticalSpacing;

  const bool wifiUp = (WiFi.status() == WL_CONNECTED) && (consecutiveDisconnects == 0);
  if (wifiUp) {
    for (int i = 0; i < BAR_COUNT; i++) {
      const int barHeight = (i + 1) * ICON_HEIGHT / BAR_COUNT;
      const int x = iconLeft + i * (BAR_WIDTH + BAR_GAP);
      const int y = iconBottom - barHeight;
      if (i < lastWifiBars) {
        renderer.fillRect(x, y, BAR_WIDTH, barHeight, true);
      } else {
        renderer.drawRect(x, y, BAR_WIDTH, barHeight, true);
      }
    }
  } else {
    const int xSize = ICON_HEIGHT;
    const int x0 = iconRight - xSize;
    const int y0 = iconBottom - xSize;
    renderer.drawLine(x0, y0, x0 + xSize, y0 + xSize, 2, true);
    renderer.drawLine(x0, y0 + xSize, x0 + xSize, y0, 2, true);
  }
}
