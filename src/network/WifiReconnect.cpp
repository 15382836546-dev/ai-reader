#include "WifiReconnect.h"

#include <Arduino.h>
#include <IPAddress.h>
#include <Logging.h>
#include <WiFi.h>
#include <atomic>
#include <util/TaskWatchdog.h>

#include "WifiCredentialStore.h"  // WIFI_STORE 宏 + WifiCredential::getInstance()/getLastConnectedSsid()/findCredential()/getCredentials()

// =====================================================================
// Wi-Fi 连接诊断增强（2026-10-12 新增）
// 【作用】原 connectSavedWifiBlocking / reconnectWifiFromWifiResult 失败时只打印最终
//   WiFi.status()(恒为 WL_DISCONNECTED=6), 无法区分"正在握手 / 被 AP 拒绝 / 密码错 / 信号丢 beacon"。
//   本段注册【一次性】STA 断连事件回调, 捕获 esp-idf 断连原因码(reason), 并在预扫描时打印目标 AP 的
//   加密方式 / RSSI / 信道 —— 这三件 + reason 码即可定位连不上的根因:
//     enc=5(WPA3_PSK)/6(WPA2_WPA3_PSK) → 路由器开 WPA3, 本固件未启用 SAE 客户端支持(最常见)
//     reason=2 AUTH_EXPIRE / 4 ASSOC_EXPIRE → AP 在【认证/关联阶段】就踢站(四次握手之前); 最常见=存的密码错 / MAC 白名单未放行 / 路由器开了 802.11r(FT)·802.11w(MFP)·TKIP 等 ESP32 协商不好的特性
//     reason=202 AUTH_FAIL / 15 4WAY_HANDSHAKE_TIMEOUT → 密码错 或 WPA3/SAE 不被支持(握手阶段才失败)
//     reason=203 ASSOC_FAIL → AP 拒绝关联(MAC 过滤 / 带机量满)
//     reason=201 NO_AP_FOUND / 200 BEACON_TIMEOUT → 关联中途 AP 消失(信号/干扰)
// =====================================================================
static std::atomic<uint8_t> g_lastDisconnectReason{0};  // 最近一次 STA 断连原因码(0=未知/未发生)
static bool g_wifiDiagEvtRegistered = false;            // 事件回调只注册一次, 防重复叠加刷屏

// 作用: 把 arduino_event_id_t=ARDUINO_EVENT_WIFI_STA_DISCONNECTED 的回调注册进 WiFi 事件系统。
//   回调内读 info.wifi_sta_disconnected.reason(esp-idf wifi_err_reason_t, uint8_t)存入原子变量, 供连接失败时打印。
//   用 once 标记保证全进程只注册一次(重复 onEvent 会叠加多次回调)。
static void registerWifiDiagEvents() {
  if (g_wifiDiagEvtRegistered) return;
  g_wifiDiagEvtRegistered = true;
  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
      const uint8_t r = info.wifi_sta_disconnected.reason;  // 作用: 取 esp-idf 断连原因码
      g_lastDisconnectReason.store(r, std::memory_order_relaxed);
      LOG_ERR("[wifiDIAG]", "STA_DISCONNECTED reason=%u (2=AUTH_EXPIRE 4=ASSOC_EXPIRE[AP在认证/关联阶段踢站,常见:密码错/MAC过滤/路由器开802.11r(w)/TKIP] 15=4WAY_HS_TIMEOUT 200=BEACON_TIMEOUT 201=NO_AP_FOUND 202=AUTH_FAIL 203=ASSOC_FAIL 204=HANDSHAKE_TIMEOUT)", r);
    }
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
}

// 作用: 把 wifi_auth_mode_t 枚举转可读字符串, 便于日志直接看出是否 WPA3(ESP32 常连不上)。
static const char* authModeToStr(int m) {
  switch (m) {
    case 0: return "OPEN";
    case 1: return "WEP";
    case 2: return "WPA_PSK";
    case 3: return "WPA2_PSK";
    case 4: return "WPA_WPA2_PSK";
    case 5: return "WPA3_PSK";
    case 6: return "WPA2_WPA3_PSK(mixed)";
    case 7: return "WPA3_ENTERPRISE";
    default: return "UNKNOWN";
  }
}

// 作用: 连接失败兜底时打印捕获到的断连原因码, 并复位为 0(避免下次误用旧值)。
static void logWifiDiagReason(const char* tag) {
  const uint8_t r = g_lastDisconnectReason.load(std::memory_order_relaxed);
  if (r != 0) {
    LOG_ERR(tag, "connect diag: last disconnect reason=%u (wifi_err_reason_t: 2=AUTH_EXPIRE/4=ASSOC_EXPIRE=AP踢站→密码错或MAC过滤或路由器特性; 202=wrong pwd/WPA3-unsupported; 203=AP rejected/MAC-filter; 201/200=AP lost/beacon; 204/15=handshake fail)", r);
  } else {
    LOG_ERR(tag, "connect diag: no disconnect reason captured (never associated; AP unreachable or beacon lost before auth)");
  }
  g_lastDisconnectReason.store(0, std::memory_order_relaxed);  // 复位, 下次连接从干净态开始
}

// 【作用】把 Wi-Fi 切到 STA 模式, 容忍"上一个上下文刚关射频"导致的 ESP_ERR_WIFI_STOP_STATE(0x3014)。
//   场景: PhonePush 列表 worker 拉完数据后 WiFi.mode(WIFI_OFF)(esp_wifi_stop 是异步的), 紧接着
//   CloudBookDownload worker 调 WiFi.mode(WIFI_STA) 会因协议栈仍在 STOP 状态而失败(返回 false),
//   进而 WiFi.scanNetworks() 返回 WL_SCAN_FAILED(-2) → 误判"AP 不在范围"。
//   WifiSelectionActivity::onExit 同样会 WIFI_OFF, 故 reconnectWifiFromWifiResult 也需本容错。
//   本函数以 50ms 间隔重试, 等 esp_wifi_stop 完成后 mode 即成功(stop 通常几百 ms 内完成)。
// 【入参】tag — 日志标签; timeoutMs — 重试总超时(默认 1500ms)。
// 【返回值】bool — true=已切到 STA; false=超时仍未成功(调用方应走失败分支, 不要继续 scan/begin)。
static bool ensureStaMode(const char* tag, unsigned long timeoutMs = 1500) {
  const unsigned long start = millis();
  while (!WiFi.mode(WIFI_STA)) {
    if (millis() - start >= timeoutMs) {
      LOG_ERR(tag, "ensureStaMode: timeout %lu ms, wifi stuck (ESP_ERR_WIFI_STOP_STATE?)", timeoutMs);
      return false;
    }
    delay(50);
    yield();
  }
  return true;
}

// 【作用】关 modem sleep + 拉满发射功率。必须在 WiFi.begin() 之后调用(begin 内部 esp_wifi_start,
//   此时 setTxPower 才生效; setSleep 设 WIFI_PS_NONE 立即生效)。
//   【根因·ESP32 专属 TCP fail】ESP32 STA 默认 WIFI_PS_MIN_MODEM(modem sleep): 射频在 AP beacon
//   间隙休眠省电 → 间歇性 SYN/SYN-ACK 丢包 + TLS 握手高延迟(实测常顶到 15s 超时边缘) →
//   "同一个网络电脑访问正常、ESP32 经常 TCP fail / 很久才连上"。
//   关掉后射频常在线, 丢包骤减(NetworkMonitor 旧注释"关 modem sleep,射频常在线,弱信号丢包骤减"亦印证)。
//   本项目活路径(NetworkMonitor/websocket 未启用)此前无人调 setSleep(false), 故 HTTPS 全程跑在 modem sleep 上。
//   setTxPower 设最大发射功率(19.5dBm), 弱信号下更稳(begin 之后才生效)。
//   [2026-11-18] 发射功率现为 17.5dBm((wifi_power_t)70, wifi_power_t 单位 0.25dBm): 从 21dBm
//   降档实验(先试 10dBm 排除满功率 PA 过驱导致 AUTH_EXPIRE/ASSOC_EXPIRE)。枚举无 17.5dBm 档
//   (WiFiGeneric.h:52-66 只有 ...18.5/17/15...), 底层 esp_wifi_set_max_tx_power 接受 8~84 任意值,
//   故直接强转数值。所有路径(连接/WifiSelection/CMD:NET/WIFITEST)已统一同步。
static void applyWifiRadioSettings() {
  WiFi.setSleep(false);                 // WIFI_PS_NONE: 射频常在线, 消除 modem sleep 丢包/握手超时
  bool setTxRs = WiFi.setTxPower((wifi_power_t)70);  // 作用: 设发射功率 17.5dBm(70*0.25dBm)
  LOG_DBG("[http]","applyWifiRadioSettings,setSleep false,setTxRs:%d",setTxRs);
}

// 见 WifiReconnect.h 的函数注释(作用/入参/返回值)。
bool reconnectWifiFromWifiResult(const WifiResult& wifi, const char* tag, unsigned long timeoutMs) {
  // 【关键】WifiSelectionActivity::onExit 已 WiFi.mode(WIFI_OFF) 关掉射频; 这里必须重新拉起 STA 协议栈,
  //   否则任何 WiFi.disconnect/begin 都会返回 0x3001 ESP_ERR_WIFI_NOT_INIT(与 main.cpp CMD:NET 同理)。
  if (wifi.ssid.empty()) {
    LOG_ERR(tag, "reconnectWifiFromWifiResult: empty ssid, cannot reconnect");
    return false;
  }

  // 【快速路径·2026-09-15】若射频当前已连上且正是目标 SSID(例如父界面返回后射频还没被 keep-alive 关掉,
  //   或本次本就要连同一个 AP), 直接复用现有连接: 省去 mode(STA)+begin 的 churn, 也避开对"已连接态"再 begin 的竞态。
  if (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0) &&
      WiFi.SSID() == wifi.ssid.c_str()) {
    LOG_INF(tag, "reconnectWifiFromWifiResult: already connected to '%s' ip=%s, reuse",
            wifi.ssid.c_str(), WiFi.localIP().toString().c_str());
    wifiRequestActive();              // 取消任何待执行的延迟关闭
    applyWifiRadioSettings();         // 确保 modem sleep 关闭 + 满发射功率(HTTPS 稳)
    WIFI_STORE.recordConnectionSuccess(wifi.ssid, wifi.password);
    return true;
  }

  // 作用: WiFi.persistent(false) 关 NVS 自动连(凭据由 WIFI_STORE/本次结果显式管理, 不写 NVS);
  //       WiFi.mode(WIFI_STA) 启动 esp_wifi 协议栈; WiFi.begin(ssid[,password]) -> wl_status_t 发起(非阻塞)连接。
  //       【关键·setAutoReconnect 必须 false】与 connectSavedWifiBlocking 同因: 关掉自动重连可避免
  //       "AP 掉线→wifi 任务扫描+关联重试忙循环(未关联前不进 sleep)→占满 CPU0 饿死 IDLE0→task_wdt"。
  //       显式 begin() 仍会发起本次连接(父界面"返回后重连"功能不受影响), 仅不再自主循环重试。
  WiFi.persistent(false);
  if (!ensureStaMode(tag)) return false;  // 容忍 onExit 刚 WIFI_OFF 的 STOP 状态竞态(0x3014)
  registerWifiDiagEvents();               // 诊断: 注册一次性 STA 断连原因码回调
  WiFi.setAutoReconnect(false);
  // 【2026-10-09 重构·与 connectSavedWifiBlocking 完全对齐】删除旧的「每 4s 无脑 re-begin 踢活」:
  //   它会在连接正在推进时把进行中的四次握手 / DHCP 清掉重来, 对"慢但正常"的 AP 永远连不上。
  //   新策略: 每轮 begin 后【耐心等满单轮预算, 中途绝不打断】; 等满才判本轮失败 → disconnect+begin
  //   进入下一轮, 最多 kMaxAttempts 轮, 全败才返回 false。
  //   ⚠️ 与 connectSavedWifiBlocking 的关键差异: 本函数是【前台主线程】同步阻塞——8 个 Activity 在
  //   startActivityForResult 回调里直接调它, 期间 UI 完全冻住(现在最坏 ~45s)。有
  //   resetTaskWatchdogIfSubscribed() 喂狗, 不会触发 TWDT 重启, 但界面会无响应。
  //
  // [2026-10-14 第二轮优化·与 connectSavedWifiBlocking 对齐]
  //   持续性 AUTH_EXPIRE 根因修复: 增加延迟 + 预热等待(详见 connectSavedWifiBlocking 注释)。
  //   注意: 本函数无 scan 结果(调用方 WifiSelectionActivity 已在退出前 scan 并选定了 AP),
  //   故无法使用带 BSSID 的 targeted begin; 但时序优化同样有效。
  constexpr int kMaxAttempts = 3;                          // 重试 3 次
  constexpr unsigned long kMinAttemptBudgetMs = 15000;    // 单轮 15s
  constexpr unsigned long kDisconnectDelayMs = 500;       // disconnect 后等 500ms
  constexpr unsigned long kRetryBackoffBaseMs = 1000;      // 重试退避基数 1000ms
  constexpr unsigned long kPreConnectDelayMs = 2000;      // mode(STA)→首次 begin 预热 2s
  // 调用方默认传 15000(WifiReconnect.h) → 15000/1=15000 < 30000 → 取 30000。
  const unsigned long attemptBudgetMs =
      (timeoutMs / static_cast<unsigned long>(kMaxAttempts) > kMinAttemptBudgetMs)
          ? (timeoutMs / static_cast<unsigned long>(kMaxAttempts))
          : kMinAttemptBudgetMs;

  // [2026-10-14] (B) ensureStaMode 成功后额外等 500ms, 让协议栈完全初始化(与 connectSavedWifiBlocking 对齐)
  delay(500);

  for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
    // [2026-10-14] 每轮 begin 前清残留关联态, 发 Deauth 帧通知 AP 清理 session(与 connectSavedWifiBlocking 对齐)
    WiFi.disconnect(true);  // [2026-10-14] 改为 true: 发 Deauth + eraseap
    delay(kDisconnectDelayMs);
    // [2026-10-14] 预热/退避: 第 1 次前等 2s, 第 2/3 次前等 1s/2s
    const unsigned long backoff = (attempt == 1) ? kPreConnectDelayMs : (kRetryBackoffBaseMs * (attempt - 1));
    if (backoff > 0) {
      LOG_INF(tag, "reconnectWifiFromWifiResult: pre-connect delay %lu ms before attempt %d/%d", backoff, attempt, kMaxAttempts);
      delay(backoff);
    }
    g_lastDisconnectReason.store(0, std::memory_order_relaxed);  // 诊断: 只统计本轮的断连原因
    wl_status_t wl;
    if (wifi.password.empty()) {
      wl = WiFi.begin(wifi.ssid.c_str());
    } else {
      wl = WiFi.begin(wifi.ssid.c_str(), wifi.password.c_str());
    }
    applyWifiRadioSettings();  // 关 modem sleep + 最大发射功率(见其注释): 消除 ESP32 专属 TCP 丢包/握手超时
    LOG_DBG(tag, "reconnectWifiFromWifiResult: SSID '%s' begin (wl=%d) attempt %d/%d, budget %lu ms",
            wifi.ssid.c_str(), (int)wl, attempt, kMaxAttempts, attemptBudgetMs);

    // 本轮耐心等待: 只判成功, 中途【不做任何打断动作】(不 disconnect、不 re-begin)。
    // 成功判据: WL_CONNECTED 且拿到非 0 IP(防 DHCP 未下发导致的假连上, 见 SystemUpdateActivity.cpp:108)。
    const unsigned long attemptStartMs = millis();
    wl_status_t lastWl = WiFi.status();  // 诊断: 记录上一次状态, 检测状态跳变(如 6→4 WL_CONNECT_FAILED)
    while (millis() - attemptStartMs < attemptBudgetMs) {
      const wl_status_t cur = WiFi.status();
      if (cur != lastWl) {  // 状态发生变化才打印, 避免每 200ms 刷屏
        LOG_DBG(tag, "reconnectWifiFromWifiResult: status %d->%d (elapsed %lu ms)", (int)lastWl, (int)cur,
                millis() - attemptStartMs);
        lastWl = cur;
      }
      if (cur == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0)) {
        LOG_INF(tag, "reconnectWifiFromWifiResult: reconnected, ip=%s (attempt %d, %lu ms)",
                WiFi.localIP().toString().c_str(), attempt, millis() - attemptStartMs);
        WIFI_STORE.recordConnectionSuccess(wifi.ssid, wifi.password);  // 落盘"已成功连接"的去重记录(下次重连优先用)
        return true;
      }
      delay(200);  // 小延时轮询, 避免空转
      yield();     // 让出 CPU: 喂看门狗 + 让 WiFi 任务推进
      resetTaskWatchdogIfSubscribed();
    }
    LOG_DBG(tag, "reconnectWifiFromWifiResult: attempt %d/%d timed out after %lu ms (status=%d)",
            attempt, kMaxAttempts, attemptBudgetMs, (int)WiFi.status());
  }
  LOG_ERR(tag, "reconnectWifiFromWifiResult: giving up after %d attempt(s) x %lu ms (status=%d)",
          kMaxAttempts, attemptBudgetMs, (int)WiFi.status());
  logWifiDiagReason(tag);  // 诊断: 打印断连原因码
  return false;
}

// 见 WifiReconnect.h 的函数注释(作用/入参/返回值)。
bool connectSavedWifiBlocking(const char* tag, unsigned long timeoutMs) {
  // 作用: WiFi.persistent(false) 关 NVS 自动连; WiFi.mode(WIFI_STA) 重新拉起 esp_wifi 协议栈
  //       (调用方之前可能 WiFi.mode(WIFI_OFF) 关过射频, 不先 mode(STA) 直接 begin 会返回 ESP_ERR_WIFI_NOT_INIT)。
  WiFi.persistent(false);
  if (!ensureStaMode(tag)) return false;  // 容忍上一上下文刚 WIFI_OFF 的 STOP 状态竞态(0x3014)
  LOG_DBG(tag,"connectSavedWifiBlocking start");
  // 作用: WIFI_STORE.load() 从 NVS(内部 flash, 不依赖 SD 卡)重新载入已存 Wi-Fi 凭据到内存单例。
  //   【注意】本重载假定调用方处于【主线程】(如 Activity::onEnter), 不在后台 pthread worker 内——
  //   后台线程不应碰持久化存储(无论 SD 还是 NVS)以免并发访问; 若在 worker 内连网,
  //   改调 connectSavedWifiBlocking(ssid, password, tag, timeoutMs) 并自行在主线程解析凭据传入。
  WIFI_STORE.load();
  const std::string& lastSsid = WIFI_STORE.getLastConnectedSsid();
  const WifiCredential* cred = nullptr;
  LOG_DBG(tag,"connectSavedWifiBlocking lastSsid:%s",lastSsid.c_str());

  if (!lastSsid.empty()) {
    cred = WIFI_STORE.findCredential(lastSsid);  // 优先用"上次连过的 SSID"
  }
  if (!cred) {
    const auto& all = WIFI_STORE.getCredentials();
    if (!all.empty()) cred = &all.front();  // 退而取凭据列表里第一个
  }
  if (!cred) {
    LOG_ERR(tag, "connectSavedWifiBlocking: no saved WiFi credential");
    return false;
  }
  // 委托给"带凭据"重载: 凭据已解析, 内部不再碰 SD 卡。
  return connectSavedWifiBlocking(cred->ssid, cred->password, tag, timeoutMs);
}

// 见 WifiReconnect.h 的函数注释(作用/入参/返回值)。
//   关键差异: 不调用 WIFI_STORE.load()(凭据由调用方从 NVS 解析好传入, 本函数不碰存储), ssid/password 由调用方在主线程解析好传入,
//   故可安全在后台 pthread worker 内调用(无 FATFS 访问)。
bool connectSavedWifiBlocking(const std::string& ssid, const std::string& password,
                              const char* tag, unsigned long timeoutMs) {
  if (ssid.empty()) {
    LOG_ERR(tag, "connectSavedWifiBlocking: empty ssid, cannot connect");
    return false;
  }
  // 【快速路径·2026-09-15】射频当前已连上且正是目标 SSID(例如宽限期内又触发连网, 射频还没被 keep-alive 关掉),
  //   直接复用现有连接, 省去扫描+重关联, 也避免"对已连接态再 scan+begin"的竞态。这正是 PhonePush 列表拉完
  //   后 10s 内立即删除的常见场景: 射频仍在, 秒连。
  if (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0) &&
      WiFi.SSID() == ssid.c_str()) {
    LOG_INF(tag, "connectSavedWifiBlocking: already connected to '%s' ip=%s, reuse",
            ssid.c_str(), WiFi.localIP().toString().c_str());
    wifiRequestActive();
    applyWifiRadioSettings();
    WIFI_STORE.recordConnectionSuccess(ssid, password);
    return true;
  }
  // 作用: 发起连网 = 现在需要 Wi-Fi 保持开启, 取消任何待执行的延迟关闭(见文件头 keep-alive 说明)。
  //   这样"退出界面→宽限期内再进入/再触发连网"时, 之前排定的延迟关闭会被撤销, 不会立刻又关又开。
  wifiRequestActive();
  // 作用: WiFi.persistent(false) 关 NVS 自动连; WiFi.mode(WIFI_STA) 启动 esp_wifi 协议栈
  //       (调用方之前可能 WiFi.mode(WIFI_OFF) 关过射频)。
  WiFi.persistent(false);
  // 容忍 PhonePush worker 刚 WiFi.mode(WIFI_OFF)(异步 esp_wifi_stop)导致的 ESP_ERR_WIFI_STOP_STATE(0x3014):
  //   不重试的话 mode 失败 → scanNetworks 返回 WL_SCAN_FAILED(-2) → 误判"AP 不在范围"。重试等 stop 完成即可。
  if (!ensureStaMode(tag)) {
    LOG_ERR(tag, "connectSavedWifiBlocking: cannot set STA mode, abort connect");
    return false;
  }
  registerWifiDiagEvents();  // 诊断: 注册一次性 STA 断连原因码回调
  LOG_DBG(tag,"connectSavedWifiBlocking(ssid) start");

  // 作用: WiFi.scanNetworks(async=false, show_hidden=true) -> int16_t 同步扫描, 返回可见 AP 数。
  //   先确认 AP 在范围, 避免"关联前"忙轮询: esp_wifi 的 modem sleep 只在 STA 关联到 AP 后才生效,
  //   关联前不进 sleep, 若 AP 不可达直接 begin 会让 wifi 任务占满 CPU0 → IDLE0 饿死 → task_wdt。
  const int scanN = WiFi.scanNetworks(/*async=*/false, /*show_hidden=*/true);
  bool ssidVisible = false;
  int targetEnc = -1, targetRssi = 0, targetCh = 0;  // 诊断: 目标 AP 的加密方式 / 关联前 RSSI / 信道
  String targetBssid;                                // 诊断: 目标 AP 的 BSSID(确认是否 mesh/多节点)
  for (int i = 0; i < scanN; ++i) {
    if (WiFi.SSID(i) == ssid.c_str()) {  // 作用: WiFi.SSID(i) -> String, 取第 i 个扫描结果 SSID
      ssidVisible = true;
      targetEnc = static_cast<int>(WiFi.encryptionType(i));  // 作用: WiFi.encryptionType(i) -> wifi_auth_mode_t, 取加密方式
      targetRssi = WiFi.RSSI(i);                                // 作用: WiFi.RSSI(i) -> int, 取关联前信号
      targetCh = WiFi.channel(i);                              // 作用: WiFi.channel(i) -> uint8_t, 取信道
      targetBssid = WiFi.BSSIDstr(i);                          // 作用: WiFi.BSSIDstr(i) -> String, 取 AP 的 MAC(BSSID)
      break;
    }
  }
  WiFi.scanDelete();  // 作用: 释放本次扫描结果占用的内存
  // [2026-10-14] scan 完后给协议栈 100ms 缓冲, 让它从"全信道扫描模式"切回"单信道 STA 模式"。
  //   立即 begin 可能在协议栈尚未完成扫描资源回收时发出 Auth Request, 导致帧丢失或时序错乱——
  //   这也是 AUTH_EXPIRE/ASSOC_EXPIRE 的可能诱因之一(尤其在高信道数/高 AP 密度环境)。
  delay(100);
  if (!ssidVisible) {
    LOG_ERR(tag, "connectSavedWifiBlocking: SSID '%s' not in range after scan (%d AP(s) found)", ssid.c_str(),
            scanN);
    return false;  // AP 不在范围 → 不 begin, 交由调用方走失败分支(标记 ERROR), 不触发关联前持续忙
  }
  // 作用: 诊断打印目标 AP 的加密/RSSI/信道/BSSID —— enc=5(WPA3)/6(WPA2_WPA3)时 ESP32 很可能因不支持 SAE 而连不上;
  //   BSSID 用于确认是否存在多个同名 DD1(mesh/多节点), 避免连错节点。
  LOG_INF(tag, "connectSavedWifiBlocking: target '%s' visible rssi=%d ch=%d enc=%d (%s) bssid=%s", ssid.c_str(),
          targetRssi, targetCh, targetEnc, authModeToStr(targetEnc), targetBssid.c_str());
  // 作用: 诊断打印【实际传入 WiFi.begin 的密码】(明文!)—— 确认 NVS 里存的 DD1 密码与预期一致。
  //   ⚠️ 安全: 此行经串口明文泄露 Wi-Fi 密码, 仅调试构建临时保留; 定位完问题后应删除, 或改为只打长度+首尾字符。
  LOG_INF(tag, "connectSavedWifiBlocking: using password(len=%u) '%s' (DEBUG PLAINTEXT, remove before ship)",
          (unsigned)password.length(), password.c_str());

  // 作用: WiFi.setAutoReconnect(false) —— 刻意关掉自动重连: 若 AP 掉线, wifi 任务停在
  //       WL_DISCONNECTED(空闲、会 yield), 不会进入"扫描+关联重试"忙循环(该循环在未关联前不进
  //       modem sleep, 会占满 CPU0 饿死 IDLE0 → task_wdt, 正是 PhonePush 闪退根因)。
  //       需要再连由调用方显式 begin(且已先 scan 确认 AP 在范围)。WiFi.begin(ssid[,password])
  //       -> wl_status_t 发起(非阻塞)连接。
  WiFi.setAutoReconnect(false);

  // 【2026-10-09 重构·用户指令】删除旧的「每 4s 无脑 re-begin 踢活」:
  //   旧逻辑 `if (millis()-lastBeginMs >= 4000 && beginAttempts < 4) { WiFi.disconnect(); ... WiFi.begin(); }`
  //   会在连接正在推进时把进行中的四次握手 / DHCP 清掉重来。对"慢但正常"的 AP(弱信号、握手重试、
  //   路由器 DHCP 慢) 是致命的——它永远活不过第 4s, 4 次机会全被自己踢掉, 表现为"begin 4 次全失败"。
  //   新策略: 每轮 begin 后【耐心等满单轮预算, 中途绝不打断】; 等满才判本轮失败 → disconnect+begin
  //   进入下一轮, 最多 kMaxAttempts 轮, 全败才返回 false。
  //   注: WiFi.status() 在关联阶段恒定返回 WL_DISCONNECTED(6), 软件无法区分"正在握手"与"卡死",
  //   所以唯一可靠策略就是不打断 + 给足时间; 2026-09-15 那个"射频从 WIFI_OFF 拉起后关联卡死"的
  //   故障改由「整轮超时后重新 begin」兜底(效果相同, 只是恢复慢一拍)。
  //
  // [2026-10-14 第二轮优化·针对持续性 AUTH_EXPIRE(reason=2)]
  //   现象: 3 次重试全部 ~1-2s 内被 AP 以 reason=2(AUTH_EXPIRE) 拒绝, 排除时序/间歇性,
  //   确认为系统性被拒。根因: AP 侧残留旧连接状态(上次 deep sleep/WIFI_OFF 强制关闭未发 Deauth),
  //   AP 认为 STA 仍处于"已连接/认证中"状态, 故拒绝同一 MAC 的新 Auth Request。
  //
  //   修复策略(三层):
  //     (A) 使用带 BSSID+channel 的 WiFi.begin(ssid, pwd, ch, bssid), 直接指定目标 AP:
  //         跳过协议栈内部的"扫描→选 AP→切换信道"流程, 直接在目标信道上向目标 BSSID 发起认证;
  //         某些 AP 对"重新扫描发现的 BSSID"和"直接指定的 BSSID"处理路径不同,
  //         后者可能绕过 AP 的某些 stale-session 检查。
  //     (B) ensureStaMode 成功后额外等 500ms, 让 esp_wifi_init/esp_wifi_start 完全初始化
  //         (内部涉及 RF 校准、PHY 初始化、任务启动等异步步骤)。
  //     (C) disconnect 后延迟增到 500ms, 并在第 1 次尝试前也加退避(共 3s 预热),
  //         给 AP 足够时间清理旧 session(inactivity timeout 通常 >1s)。
  constexpr int kMaxAttempts = 3;                          // 重试 3 次
  constexpr unsigned long kMinAttemptBudgetMs = 15000;    // 单轮 15s
  constexpr unsigned long kDisconnectDelayMs = 500;       // disconnect 后等 500ms(原 50→200→500)
  constexpr unsigned long kRetryBackoffBaseMs = 1000;      // 重试退避基数 1000ms(原 500)
  constexpr unsigned long kPreConnectDelayMs = 2000;      // [新增] mode(STA)→首次 begin 之间额外等 2s
  // 尊重调用方传入的更大 timeoutMs: 若它比 30s 还大, 则按它等(保持"总预算"语义);
  //   调用方普遍传 20000 → 20000/1=20000 < 30000 → 取 30000, 总预算由 20s 抬到 30s。
  //   失败直接返回 false: 后台路径(配网/传书/PhonePush/上报)由各自界面/重试入口决定是否再连一次。
  const unsigned long attemptBudgetMs =
      (timeoutMs / static_cast<unsigned long>(kMaxAttempts) > kMinAttemptBudgetMs)
          ? (timeoutMs / static_cast<unsigned long>(kMaxAttempts))
          : kMinAttemptBudgetMs;

  // 作用: 诊断打印 ESP32 自己的 STA MAC —— 若路由器开了 MAC 白名单, 需把这个 MAC 加进允许列表才能连上。
  LOG_INF(tag, "connectSavedWifiBlocking: station MAC=%s (add to AP whitelist if MAC-filtering enabled)",
          WiFi.macAddress().c_str());

  // [2026-10-14] (B) ensureStaMode 成功后额外等 500ms, 让 esp_wifi_init/start 完成内部异步初始化
  //   (RF calib / PHY init / wifi task startup)。立即 begin 可能在协议栈未就绪时发出帧,
  //   导致 Auth Request 格式不完整或丢失 → AP 无响应或拒绝。
  delay(500);

  for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
    // [2026-10-14] (C) 每轮 begin 前清残留关联态。
    // [2026-10-14 关键修复·Deauth] 使用 disconnect(true) 发 Deauth 帧给 AP:
    //   原 disconnect() 默认 false = 仅断开关联、不发 Deauth → AP 不知道 STA 已离开,
    //   仍保留该 MAC 的 session → 新 Auth Request 被以"重复认证"拒绝 → reason=2(AUTH_EXPIRE)。
    //   disconnect(true) 会触发 esp_wifi_deauth(Reason=LEAVING) 向 AP 发送 IEEE 802.11 Deauth 帧,
    //   AP 收到后立即清理该 STA 的 session(认证缓存/关联状态), 下次新 Auth Request 可正常通过。
    WiFi.disconnect(true);  // [2026-10-14] 改为 true: 发 Deauth + eraseap 驱动缓存
    delay(kDisconnectDelayMs);  // 500ms
    // [2026-10-14] 每次重试前加指数退避(含第 1 次前的预热等待)
    const unsigned long backoff = (attempt == 1) ? kPreConnectDelayMs : (kRetryBackoffBaseMs * (attempt - 1));
    if (backoff > 0) {
      LOG_INF(tag, "connectSavedWifiBlocking: pre-connect delay %lu ms before attempt %d/%d", backoff, attempt, kMaxAttempts);
      delay(backoff);
    }
    g_lastDisconnectReason.store(0, std::memory_order_relaxed);  // 诊断: 只统计本轮的断连原因
    wl_status_t wl;
    // [2026-10-14] (A) 使用带 channel+bssid 的 WiFi.begin(), 直接指定目标 AP:
    //   跳过协议栈内部的"扫描→选 AP→切换信道"流程, 直接在目标信道向目标 BSSID 发起认证。
    //   参数: ssid, password, channel(0=自动, 这里用扫描结果的目标信道), bssid(6 字节 MAC, nullptr=自动)。
    //   注意: targetBssid 是 String("xx:xx:xx:xx:xx:xx")格式, 需转为 uint8_t[6]。
    uint8_t bssidBytes[6] = {0};
    if (targetBssid.length() == 17 && targetBssid[2] == ':' && targetBssid[5] == ':') {
      // 解析 "AA:BB:CC:DD:EE:FF" 格式 BSSID 为 6 字节数组
      sscanf(targetBssid.c_str(), "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
             &bssidBytes[0], &bssidBytes[1], &bssidBytes[2],
             &bssidBytes[3], &bssidBytes[4], &bssidBytes[5]);
      LOG_DBG(tag, "connectSavedWifiBlocking: using targeted begin with ch=%d bssid=%s", targetCh, targetBssid.c_str());
      wl = WiFi.begin(ssid.c_str(), password.c_str(), targetCh, bssidBytes);
    } else {
      // BSSID 解析失败(不应发生, 兜底用普通 begin)
      LOG_INF(tag, "connectSavedWifiBlocking: BSSID parse failed('%s'), fallback to untargeted begin", targetBssid.c_str());
      if (password.empty()) {
        wl = WiFi.begin(ssid.c_str());
      } else {
        wl = WiFi.begin(ssid.c_str(), password.c_str());
      }
    }
    applyWifiRadioSettings();  // 关 modem sleep + 最大发射功率(见其注释): 消除 ESP32 专属 TCP 丢包/握手超时
    // [2026-10-12] begin 日志带上扫描期 RSSI(targetRssi, dBm 负值越接近 0 越强):
    //   关联前信号一目了然, 用于诊断天线接触/无线充电圈干扰等硬件因素(装/拆线圈对比同 AP 的 RSSI)。
    LOG_DBG(tag, "connectSavedWifiBlocking: SSID '%s' begin (wl=%d, rssi=%d dBm) attempt %d/%d, budget %lu ms",
            ssid.c_str(), (int)wl, targetRssi, attempt, kMaxAttempts, attemptBudgetMs);

    // 本轮耐心等待: 只判成功, 中途【不做任何打断动作】(不 disconnect、不 re-begin)。
    // 成功判据同旧版: WL_CONNECTED 且拿到非 0 IP(防 DHCP 未下发导致的假连上, 见 SystemUpdateActivity.cpp:108)。
    const unsigned long attemptStartMs = millis();
    wl_status_t lastWl = WiFi.status();  // 诊断: 记录上一次状态, 检测状态跳变(如 6→4 WL_CONNECT_FAILED)
    while (millis() - attemptStartMs < attemptBudgetMs) {
      const wl_status_t cur = WiFi.status();
      if (cur != lastWl) {  // 状态发生变化才打印, 避免每 200ms 刷屏
        LOG_DBG(tag, "connectSavedWifiBlocking: status %d->%d (elapsed %lu ms)", (int)lastWl, (int)cur,
                millis() - attemptStartMs);
        lastWl = cur;
      }
      if (cur == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0)) {
        // [2026-10-12] 成功日志带上关联后的实时 RSSI(WiFi.RSSI() -> int32_t dBm, 已关联时有效):
        //   与 begin 行的扫描期 rssi 对比, 可看出关联前后信号变化(掉 10dB+ 提示天线失配/干扰)。
        LOG_INF(tag, "connectSavedWifiBlocking: connected, ip=%s rssi=%d dBm (attempt %d, %lu ms)",
                WiFi.localIP().toString().c_str(), (int)WiFi.RSSI(), attempt, millis() - attemptStartMs);
        WIFI_STORE.recordConnectionSuccess(ssid, password);  // 落盘"已成功连接"的去重记录
        return true;
      }
      delay(200);  // 小延时轮询, 避免空转
      yield();     // 让出 CPU: 喂看门狗 + 让 WiFi 任务推进
      resetTaskWatchdogIfSubscribed();
    }
    LOG_DBG(tag, "connectSavedWifiBlocking: attempt %d/%d timed out after %lu ms (status=%d)",
            attempt, kMaxAttempts, attemptBudgetMs, (int)WiFi.status());
  }
  LOG_ERR(tag, "connectSavedWifiBlocking: giving up after %d attempt(s) x %lu ms (status=%d)",
          kMaxAttempts, attemptBudgetMs, (int)WiFi.status());
  logWifiDiagReason(tag);  // 诊断: 打印断连原因码
  return false;
}

// ===========================================================================
// Wi-Fi 延迟关闭(keep-alive) —— 见 WifiReconnect.h 顶部说明
// ===========================================================================

// g_wifiOffAtMs: 待执行关闭的到期时刻(ms, 取自 millis()); 0 表示"无待关闭"。
//   用 std::atomic 保护, 主线程(tick 真正关)与后台 pthread worker(排定/取消)可并发访问。
static std::atomic<unsigned long> g_wifiOffAtMs{0};

void wifiRequestActive() {
  // 作用: 清零待关闭计时 → 取消任何已排定的延迟关闭(wifiKeepAliveTick 不再触发关闭)。
  //   典型时机: 进入联网界面 / connectSavedWifiBlocking 发起连接前, 表示"现在还需要 Wi-Fi"。
  g_wifiOffAtMs.store(0, std::memory_order_relaxed);
}

void wifiScheduleDeferredOff(unsigned long delayMs) {
  // 作用: 把"关闭时刻"排定为 now+delayMs; 若已排定且【更晚】到期则保持不动(避免被提前关),
  //   否则刷新为 target(正常排定 / 延长宽限)。
  const unsigned long target = millis() + delayMs;
  const unsigned long prev = g_wifiOffAtMs.load(std::memory_order_relaxed);
  if (prev != 0 && prev > target) return;  // 已有更晚到期, 保持(不缩短宽限)
  g_wifiOffAtMs.store(target, std::memory_order_relaxed);
}

void wifiKeepAliveTick() {
  // 作用: 主循环每轮调用, 到期且无新激活请求才真正关射频。
  const unsigned long offAt = g_wifiOffAtMs.load(std::memory_order_relaxed);
  if (offAt == 0) return;  // 无待关闭
  // 用有符号差处理 millis() 回绕(约 49 天一轮): 差<0 表示尚未到期(含回绕情形)。
  if (static_cast<long>(millis() - offAt) < 0) return;  // 宽限期未到
  if (WiFi.getMode() != WIFI_OFF) {
    LOG_INF("[wifiKA]", "grace expired, WiFi.mode(WIFI_OFF)");
    WiFi.mode(WIFI_OFF);  // 真正关射频归还低功耗
  }
  g_wifiOffAtMs.store(0, std::memory_order_relaxed);  // 清零, 避免重复触发
}
