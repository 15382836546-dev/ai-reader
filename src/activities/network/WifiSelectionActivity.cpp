#include "WifiSelectionActivity.h"

#include <GfxRenderer.h>
#include <HalClock.h>
#include <I18n.h>
#include <Logging.h>
#include <WiFi.h>

#include <algorithm>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "WifiCredentialStore.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"

void WifiSelectionActivity::setPresetCredentials(const char* ssid, const char* password) {
  // 作用: 记录外部下发的账号/密码, 供 onEnter 跳过扫描直接连接。
  //       仅当 ssid 非空有效; password 可为 nullptr(开放网络)。
  if (ssid && ssid[0] != '\0') {
    presetSsid_ = ssid;
    presetPassword_ = (password ? password : "");
    hasPreset_ = true;
  }
}

void WifiSelectionActivity::onEnter() {
  Activity::onEnter();

  // 【2026-08-13】进入本界面即打开 Wi-Fi 射频(STA 模式), 供后续扫描/自动连接/手动连接使用。
  // 作用: WiFi.mode(WIFI_STA) -> 初始化并启动 esp_wifi 协议栈; 若当前已是 STA 则为空操作
  //       (WiFiGeneric.cpp: mode() 在 cm==m 时直接 return true), 不会打断既有连接。
  WiFi.mode(WIFI_STA);

  // Load saved WiFi credentials from NVS(内部 flash, 不依赖 SD 卡)
  {
    RenderLock lock(*this);
    WIFI_STORE.load();
  }

  // Reset state
  selectedNetworkIndex = 0;
  networks.clear();
  realNetworkCount = 0;
  state = WifiSelectionState::SCANNING;
  selectedSSID.clear();
  connectedIP.clear();
  connectionError.clear();
  enteredPassword.clear();
  usedSavedPassword = false;
  forgetPromptSelection = 0;
  autoConnecting = false;
  manualNetworkListRequested = false;
  autoAttemptedSsids.clear();
  autoAttemptedSsids.reserve(WIFI_STORE.getCredentials().size());

  // 【2026-08-15】外部预设凭据直连(CMD:WIFI): 跳过扫描/列表, 直接进入"连接中"并连接
  if (hasPreset_) {
    selectedSSID = presetSsid_;
    enteredPassword = presetPassword_;
    selectedRequiresPassword = !presetPassword_.empty();  // 有密码 -> 需密码连接; 空 -> 开放网络
    usedSavedPassword = false;   // 预设凭据视为"仅本次输入"; 连上后由 checkConnectionStatus 自动 recordConnectionSuccess 落盘
    LOG_DBG("WIFI", "Preset connect from CMD: SSID=%s pwLen=%zu", selectedSSID.c_str(), enteredPassword.size());
    attemptConnection();         // 内部置 state=CONNECTING, 下一帧 loop 进入 checkConnectionStatus
    return;
  }

  // Cache MAC address for display
  uint8_t mac[6];
  WiFi.macAddress(mac);
  char macStr[64];
  snprintf(macStr, sizeof(macStr), "%s %02x-%02x-%02x-%02x-%02x-%02x", tr(STR_MAC_ADDRESS), mac[0], mac[1], mac[2],
           mac[3], mac[4], mac[5]);
  cachedMacAddress = std::string(macStr);

  // Trigger first update to show scanning message
  requestUpdate();

  // Attempt to auto-connect to known networks. Try the last successful
  // network first for speed, then scan and try any visible saved networks by
  // signal strength. The user can interrupt this and show the scan result.
  if (allowAutoConnect && !WIFI_STORE.getCredentials().empty()) {
    const std::string lastSsid = WIFI_STORE.getLastConnectedSsid();
    if (!lastSsid.empty()) {
      const auto* cred = WIFI_STORE.findCredential(lastSsid);
      if (cred && tryAutoConnectCredential(*cred)) {
        return;
      }
    }

    startWifiScan(true);
    return;
  }

  // Fallback to scanning
  startWifiScan();
}

void WifiSelectionActivity::onExit() {
  Activity::onExit();

  LOG_DBG("WIFI", "Free heap at onExit start: %d bytes", ESP.getFreeHeap());

  // Stop any ongoing WiFi scan
  LOG_DBG("WIFI", "Deleting WiFi scan...");
  WiFi.scanDelete();
  LOG_DBG("WIFI", "Free heap after scanDelete: %d bytes", ESP.getFreeHeap());

  // 【2026-08-13】离开本界面即关闭 Wi-Fi 射频省电: WiFi.mode(WIFI_OFF) -> esp_wifi_stop,
  //   释放射频与协议栈, 与 PhonePushActivity 的 onExit 行为保持一致(进入开/退出关)。
  // ⚠️ 注意: 此前此处故意不关, 因为 CrossPointWebServerActivity / OtaUpdateActivity / FontDownloadActivity /
  //   ClockSyncActivity / CalibreConnectActivity / KOReaderSyncActivity / KOReaderAuthActivity /
  //   OpdsBookBrowserActivity 等多个父界面都是"借 WifiSelectionActivity 连好网后返回、连接仍保持"来干活的。
  //   现改为退出即关, 这些父界面若仍需联网, 必须在返回后自行 WiFi.begin() 重连(否则会拿到已关的射频)。
  WiFi.mode(WIFI_OFF);

  LOG_DBG("WIFI", "Free heap at onExit end: %d bytes", ESP.getFreeHeap());
}

void WifiSelectionActivity::startWifiScan(const bool autoScan) {
  autoConnecting = autoScan;
  manualNetworkListRequested = false;
  state = WifiSelectionState::SCANNING;
  networks.clear();
  requestUpdate();

  // Set WiFi mode to station
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);

  // Start async scan
  WiFi.scanNetworks(true);  // true = async scan
}

void WifiSelectionActivity::processWifiScanResults() {
  const int16_t scanResult = WiFi.scanComplete();

  if (scanResult == WIFI_SCAN_RUNNING) {
    // Scan still in progress
    return;
  }

  if (scanResult == WIFI_SCAN_FAILED) {
    networks.clear();
    realNetworkCount = 0;
    appendHiddenNetworkEntry();
    autoConnecting = false;
    manualNetworkListRequested = false;
    state = WifiSelectionState::NETWORK_LIST;
    selectedNetworkIndex = 0;
    requestUpdate();
    return;
  }

  // Scan complete, process results — deduplicate in-place, keeping strongest signal
  networks.clear();
  networks.reserve(scanResult);

  for (int i = 0; i < scanResult; i++) {
    char ssid[33];
    strlcpy(ssid, WiFi.SSID(i).c_str(), sizeof(ssid));
    const int32_t rssi = WiFi.RSSI(i);

    // Skip hidden networks (empty SSID)
    if (ssid[0] == '\0') {
      continue;
    }

    auto it =
        std::find_if(networks.begin(), networks.end(), [&ssid](const WifiNetworkInfo& n) { return n.ssid == ssid; });
    if (it == networks.end()) {
      WifiNetworkInfo network;
      network.ssid = ssid;
      network.rssi = rssi;
      network.isEncrypted = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
      network.hasSavedPassword = WIFI_STORE.hasSavedCredential(network.ssid);
      networks.push_back(std::move(network));
    } else if (rssi > it->rssi) {
      it->rssi = rssi;
      it->isEncrypted = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
    }
  }

  // Sort: saved-password networks first, then by signal strength (strongest first)
  std::sort(networks.begin(), networks.end(), [](const WifiNetworkInfo& a, const WifiNetworkInfo& b) {
    if (a.hasSavedPassword != b.hasSavedPassword) {
      return a.hasSavedPassword;
    }
    return a.rssi > b.rssi;
  });

  realNetworkCount = networks.size();
  appendHiddenNetworkEntry();

  WiFi.scanDelete();

  if (autoConnecting && !manualNetworkListRequested && tryNextSavedNetworkFromScan()) {
    return;
  }

  autoConnecting = false;
  manualNetworkListRequested = false;
  state = WifiSelectionState::NETWORK_LIST;
  selectedNetworkIndex = 0;
  requestUpdate();
}

void WifiSelectionActivity::appendHiddenNetworkEntry() {
  // Synthetic list entry that lets the user type an SSID that is not broadcast.
  // ESP32 can join hidden APs as long as the SSID is supplied to WiFi.begin().
  WifiNetworkInfo placeholder;
  placeholder.rssi = 0;
  placeholder.isEncrypted = true;  // Treated as encrypted; an empty password still connects open APs
  placeholder.hasSavedPassword = false;
  placeholder.isHiddenPlaceholder = true;
  networks.push_back(std::move(placeholder));
}

void WifiSelectionActivity::selectNetwork(const int index) {
  if (index < 0 || index >= static_cast<int>(networks.size())) {
    return;
  }

  const auto& network = networks[index];

  // Synthetic "Add hidden network..." entry: prompt the user to type the SSID first
  if (network.isHiddenPlaceholder) {
    promptHiddenSsid();
    return;
  }

  selectedSSID = network.ssid;
  selectedRequiresPassword = network.isEncrypted;
  usedSavedPassword = false;
  enteredPassword.clear();
  autoConnecting = false;

  // [2026-10-15] 已保存密码的 Wi-Fi: 不再直连, 改为弹出密码框让用户重新输入。
  //   新输入的密码写入 enteredPassword, 连接成功后经 recordConnectionSuccess 覆盖原存储密码
  //   (见 checkConnectionStatus 成功分支 :558), 后续连接全部使用新密码。
  //   usedSavedPassword 保持 false(已重新输密, 非"使用已存密"语义); 密码框不预填旧密。
  if (selectedRequiresPassword) {
    promptPasswordEntry();
  } else {
    // Connect directly for open networks
    attemptConnection();
  }
}

void WifiSelectionActivity::promptPasswordEntry() {
  // Show password entry
  state = WifiSelectionState::PASSWORD_ENTRY;
  // Don't allow screen updates while changing activity
  startActivityForResult(std::make_unique<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_ENTER_WIFI_PASSWORD),
                                                                 "",  // No initial text
                                                                 64,  // Max password length
                                                                 InputType::Password),
                         [this](const ActivityResult& result) {
                           if (result.isCancelled) {
                             state = WifiSelectionState::NETWORK_LIST;
                           } else {
                             enteredPassword = std::get<KeyboardResult>(result.data).text;
                             // state will be updated in next loop iteration
                           }
                         });
}

void WifiSelectionActivity::promptHiddenSsid() {
  selectedSSID.clear();
  selectedRequiresPassword = true;  // Hidden networks are usually encrypted; empty password still joins open APs
  usedSavedPassword = false;
  enteredPassword.clear();
  autoConnecting = false;

  // Suppress rendering during the activity transition (see render()).
  state = WifiSelectionState::HIDDEN_SSID_ENTRY;
  startActivityForResult(std::make_unique<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_ENTER_WIFI_SSID),
                                                                 "",  // No initial text
                                                                 32,  // Max SSID length (IEEE 802.11: 32 bytes)
                                                                 InputType::Text),
                         [this](const ActivityResult& result) {
                           if (result.isCancelled) {
                             state = WifiSelectionState::NETWORK_LIST;
                             return;
                           }
                           selectedSSID = std::get<KeyboardResult>(result.data).text;
                           if (selectedSSID.empty()) {
                             state = WifiSelectionState::NETWORK_LIST;
                           }
                           // Otherwise stay in HIDDEN_SSID_ENTRY; loop() continues the flow.
                         });
}

bool WifiSelectionActivity::hasAttemptedAutoSsid(const std::string& ssid) const {
  return std::find(autoAttemptedSsids.begin(), autoAttemptedSsids.end(), ssid) != autoAttemptedSsids.end();
}

bool WifiSelectionActivity::tryAutoConnectCredential(const WifiCredential& cred) {
  if (hasAttemptedAutoSsid(cred.ssid)) {
    return false;
  }

  LOG_DBG("WIFI", "Attempting saved network: %s", cred.ssid.c_str());
  autoAttemptedSsids.push_back(cred.ssid);
  selectedSSID = cred.ssid;
  enteredPassword = cred.password;
  selectedRequiresPassword = !cred.password.empty();
  usedSavedPassword = true;
  autoConnecting = true;
  manualNetworkListRequested = false;
  attemptConnection();
  requestUpdate();
  return true;
}

bool WifiSelectionActivity::tryNextSavedNetworkFromScan() {
  for (const auto& network : networks) {
    if (!network.hasSavedPassword || hasAttemptedAutoSsid(network.ssid)) {
      continue;
    }

    const auto* cred = WIFI_STORE.findCredential(network.ssid);
    if (cred && tryAutoConnectCredential(*cred)) {
      return true;
    }
  }
  return false;
}

void WifiSelectionActivity::handleAutoConnectFailure() {
  LOG_DBG("WIFI", "Saved network failed: %s", selectedSSID.c_str());
  WiFi.disconnect();

  if (!networks.empty()) {
    if (tryNextSavedNetworkFromScan()) {
      return;
    }
    autoConnecting = false;
    state = WifiSelectionState::NETWORK_LIST;
    selectedNetworkIndex = 0;
    requestUpdate();
    return;
  }

  startWifiScan(true);
}

void WifiSelectionActivity::showNetworkListFromAutoConnect() {
  LOG_DBG("WIFI", "User requested manual network list");
  WiFi.disconnect();
  autoConnecting = false;
  manualNetworkListRequested = true;

  if (networks.empty()) {
    startWifiScan(false);
    return;
  }

  state = WifiSelectionState::NETWORK_LIST;
  selectedNetworkIndex = 0;
  requestUpdate();
}

void WifiSelectionActivity::attemptConnection() {
  state = autoConnecting ? WifiSelectionState::AUTO_CONNECTING : WifiSelectionState::CONNECTING;
  // 诊断: 重置状态日志去抖, 让每次新连接都从头打印
  lastLoggedWifiStatus_ = -1;
  lastStatusLogMs_ = 0;
  connectedIP.clear();
  connectionError.clear();
  requestUpdate();

  WiFi.persistent(false);  // 凭据由 WIFI_STORE 管理, 关 NVS 自动连(避免 SDK 偷偷拿旧凭证重连)
  WiFi.scanDelete();       // 释放可能仍被 SDK 持有的扫描会话

  // 【关键·对齐 WifiReconnect.cpp 的 ensureStaMode】重试把 STA 协议栈拉到"已启动"状态,
  //   容忍上一上下文(WifiSelection::onExit 的 WiFi.mode(WIFI_OFF) 或开机)触发的异步 esp_wifi_stop 竞态
  //   (ESP_ERR_WIFI_STOP_STATE 0x3014): 若不重试, mode 失败 -> begin 内部 esp_wifi_connect 静默失败,
  //   状态永久卡在 WL_DISCONNECTED(6)。50ms 间隔重试, 等 stop 完成(通常几百 ms)即成功。
  int staRetry = 0;
  while (!WiFi.mode(WIFI_STA)) {
    delay(50);
    yield();  // 让出 CPU: 让 WiFi 任务推进 stop->start 状态机
    if (++staRetry > 30) {  // 30*50ms = 1.5s 上限
      LOG_ERR("WIFI", "attemptConnection: STA mode never ready (STOP-state stuck?), abort");
      connectionError = tr(STR_ERROR_GENERAL_FAILURE);
      if (autoConnecting) {
        handleAutoConnectFailure();
      } else {
        state = WifiSelectionState::CONNECTION_FAILED;
        requestUpdate();
      }
      return;
    }
  }

  // 【关键·对齐 connectSavedWifiBlocking】begin 前先同步扫描, 双重目的:
  //   ① 确认目标 AP 在射频可达范围内 —— 直接回答"是信号/距离问题还是代码问题":
  //      扫描能看到该 SSID -> 非距离问题, 失败必在关联/认证(代码或密码);
  //      扫描看不到 -> 是射频够不着(天线被 e-ink 屏/金属屏蔽或真距离过远), 即"硬件/射频"层面问题。
  //   ② 扫描会把射频拉到干净工作状态, 为 begin 创造确定上下文(规避 SCAN_PROCESSING 竞态)。
  const int scanN = WiFi.scanNetworks(/*async=*/false, /*show_hidden=*/true);
  int foundRssi = 0;
  bool ssidVisible = false;
  for (int i = 0; i < scanN; ++i) {
    if (WiFi.SSID(i) == selectedSSID.c_str()) {
      ssidVisible = true;
      foundRssi = WiFi.RSSI(i);
      break;
    }
  }
  WiFi.scanDelete();
  LOG_DBG("WIFI", "Prescan: target='%s' visible=%d foundRssi=%d scannedAPs=%d",
          selectedSSID.c_str(), ssidVisible, foundRssi, scanN);
  if (!ssidVisible) {
    // 射频范围内看不到该 SSID: 判为"网络不在范围内/信号太弱", 不再空转 begin
    // (避免关联前忙循环占满 CPU0 饿死 IDLE0 -> task_wdt)。这是"射频/天线"问题, 不是连接代码问题。
    LOG_ERR("WIFI", "attemptConnection: SSID '%s' NOT in range after scan (range/antenna issue, not code)",
            selectedSSID.c_str());
    connectionError = tr(STR_ERROR_NETWORK_NOT_FOUND);
    WiFi.disconnect();
    if (autoConnecting) {
      handleAutoConnectFailure();
    } else {
      state = WifiSelectionState::CONNECTION_FAILED;
      requestUpdate();
    }
    return;
  }

  // 目标可见: 走与已验证可联网路径(reconnectWifiFromWifiResult / connectSavedWifiBlocking)完全一致的序列
  WiFi.setAutoReconnect(false);  // 关 SDK 自动重连: 避免 AP 掉线后 wifi 任务"扫描+关联重试"忙循环占满 CPU0 饿死看门狗
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);

  // 设置 hostname 便于路由器识别(替代默认 esp32-xxxxxxxx)
  String mac = WiFi.macAddress();
  mac.replace(":", "");
  String hostname = "CrossPoint-Reader-" + mac;
  WiFi.setHostname(hostname.c_str());

  // 诊断: 打印本次连接目标与超时(注意: begin 返回 WL_DISCONNECTED(6) 属正常——表示"已发起, 尚未连上",
  //   真正的成败靠 checkConnectionStatus 轮询 WiFi.status() 判定, 而不是 begin 的返回值)
  LOG_DBG("WIFI", "attemptConnection: SSID=%s saved=%d pwLen=%zu auto=%d timeout=%lums targetRssi=%d",
          selectedSSID.c_str(), usedSavedPassword, enteredPassword.size(), autoConnecting,
          autoConnecting ? AUTO_CONNECTION_TIMEOUT_MS : CONNECTION_TIMEOUT_MS, foundRssi);

  wl_status_t beginRc;
  if (selectedRequiresPassword && !enteredPassword.empty()) {
    beginRc = WiFi.begin(selectedSSID.c_str(), enteredPassword.c_str());
  } else {
    beginRc = WiFi.begin(selectedSSID.c_str());
  }
  LOG_DBG("WIFI", "WiFi.begin -> rc=%d (WL_CONNECTED=3; rc=6 表示已发起/未连上, 属正常)", static_cast<int>(beginRc));

  // 【关键·对齐工作路径】begin 之后立即关 modem sleep + 拉满发射功率:
  //   setSleep(false) 让射频常在线, 消除 ESP32 专属的"beacon 间隙休眠 -> 关联/SYN 丢包 -> 卡死/超时"问题;
  //   [2026-11-18] setTxPower 现为 17.5dBm((wifi_power_t)70): 与 WifiReconnect.cpp 的
  //   applyWifiRadioSettings 统一(枚举无 17.5dBm 档, 底层 0.25dBm 单位强转)。
  //   二者必须在 begin 之后调用(begin 内部 esp_wifi_start 后 setTxPower 才生效)。
  WiFi.setSleep(false);                  // WIFI_PS_NONE: 射频常在线
  WiFi.setTxPower((wifi_power_t)70);     // 作用: 设发射功率 17.5dBm(70*0.25dBm)

  // 连接计时起点设在真正发起连接之后, 让超时预算覆盖"关联+DHCP", 不被上面的同步扫描占用
  connectionStartTime = millis();
}

void WifiSelectionActivity::checkConnectionStatus() {
  if (state != WifiSelectionState::CONNECTING && state != WifiSelectionState::AUTO_CONNECTING) {
    return;
  }

  const wl_status_t status = WiFi.status();
  const unsigned long now = millis();
  const unsigned long elapsed = now - connectionStartTime;
  const unsigned long timeoutMs = autoConnecting ? AUTO_CONNECTION_TIMEOUT_MS : CONNECTION_TIMEOUT_MS;

  // 诊断: 每 1s 或状态变化打印一次, 用于判断弱信号下关联+DHCP 是否超过超时而失败
  if (status != static_cast<wl_status_t>(lastLoggedWifiStatus_) || (now - lastStatusLogMs_ >= 1000)) {
    LOG_DBG("WIFI", "checkConnection: status=%d elapsed=%lums/%lums", static_cast<int>(status), elapsed, timeoutMs);
    lastLoggedWifiStatus_ = static_cast<int>(status);
    lastStatusLogMs_ = now;
  }

  // 【2026-10-09·对齐 connectSavedWifiBlocking 成功判据】WL_CONNECTED 只表示"已关联到 AP",
  //   此时 DHCP 可能尚未下发 IP(WiFi.localIP() 仍是 0.0.0.0) ——若直接进成功分支, 界面会显示
  //   "已连上"但后续 HTTPS / 传书 / 下载必然失败。故与 WifiReconnect.cpp 的 connectSavedWifiBlocking
  //   统一: 必须 WL_CONNECTED 且 localIP != 0.0.0.0 才算成功(该坑见 SystemUpdateActivity.cpp:108 注释)。
  //   未拿到 IP 时【继续轮询等 DHCP】, 直到本界面超时(手动 30s / 自动 20s)才判失败。
  if (status == WL_CONNECTED && WiFi.localIP() == IPAddress(0, 0, 0, 0)) {
    if (elapsed > timeoutMs) {  // 关联成功但 DHCP 迟迟不下发 → 按连接超时处理
      WiFi.disconnect();
      LOG_DBG("WIFI", "TIMEOUT(dhcp pending): SSID=%s elapsed=%lums > timeout=%lums localIP=0.0.0.0",
              selectedSSID.c_str(), elapsed, timeoutMs);
      connectionError = tr(STR_ERROR_CONNECTION_TIMEOUT);
      if (autoConnecting) {
        handleAutoConnectFailure();
        return;
      }
      state = WifiSelectionState::CONNECTION_FAILED;
      requestUpdate();
      return;
    }
    // 节流 1s 打一条诊断: 区分"DHCP 慢"与"根本没 DHCP"
    if (now - lastStatusLogMs_ >= 1000) {
      LOG_DBG("WIFI", "checkConnection: WL_CONNECTED but localIP=0.0.0.0 (DHCP pending), elapsed=%lums", elapsed);
      lastStatusLogMs_ = now;
    }
    return;  // 继续等 DHCP: 既不进成功分支, 也不判失败
  }

  if (status == WL_CONNECTED) {
    // Successfully connected
    // [2026-10-14] 先捕获"是否自动连接"(:525 下方会把 autoConnecting 复位为 false, 之后无法区分来源):
    //   wasAutoConnect=true 表示开机进入本界面时的自动连流程(tryAutoConnectCredential), 成功后仍走"立即完成"。
    const bool wasAutoConnect = autoConnecting;
    IPAddress ip = WiFi.localIP();
    char ipStr[16];
    snprintf(ipStr, sizeof(ipStr), "%d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
    connectedIP = ipStr;
    autoConnecting = false;

    LOG_DBG("WIFI", "CONNECT OK: SSID=%s elapsed=%lums ip=%s", selectedSSID.c_str(), elapsed, ipStr);

#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 2
    uint8_t connectedBssid[6] = {};
    WiFi.BSSID(connectedBssid);
    LOG_DBG("WIFI", "Connected BSSID: %02x:%02x:%02x:%02x:%02x:%02x, channel: %d, RSSI: %d dBm",
            static_cast<unsigned>(connectedBssid[0]), static_cast<unsigned>(connectedBssid[1]),
            static_cast<unsigned>(connectedBssid[2]), static_cast<unsigned>(connectedBssid[3]),
            static_cast<unsigned>(connectedBssid[4]), static_cast<unsigned>(connectedBssid[5]), WiFi.channel(),
            WiFi.RSSI());
#endif

    // Sync RTC from NTP on the first successful WiFi connection only. The DS3231
    // drifts ~2 ppm so one sync is enough; users can force a re-sync from
    // Settings > Customise Status Bar > Sync clock now.
    if (halClock.isAvailable() && !SETTINGS.clockHasBeenSynced) {
      if (halClock.syncFromNTP()) {
        SETTINGS.clockHasBeenSynced = 1;
        SETTINGS.saveToFile();
      }
    }

    // 连接成功落地: 去重写进 NVS(savednetworklist), 并设为 lastConnectedSsid。
    //   enteredPassword 在本活动所有路径(手动输密 / 用已存密 / 预设凭据)都被赋值为"本次实际用于连接的密码",
    //   故此处直接用它即可, 无需再分支查找。
    //   RenderLock 保护渲染互斥(与渲染线程不并发写帧缓冲); NVS 写由 WIFI_STORE 内部 storeMutex 再保护。
    {
      RenderLock lock(*this);
      WIFI_STORE.recordConnectionSuccess(selectedSSID, enteredPassword);
    }

    // [2026-10-14] encrypted 网络手动连接成功 → 停留成功页(见 renderConnected 新文案):
    //   "Added "<ssid>" to Saved Networks and set as current Network"。
    //   落盘在上方 recordConnectionSuccess 已完成: 去重写入 savednetworklist + lastConnectedSsid=本网络
    //   (lastConnectedSsid 即"当前默认联网 Wi-Fi": 开机自动重连 / WifiReconnect 都以它为最高优先)。
    //   以下三类保持原"立即完成"行为, 不打断流程:
    //     ① 开放网络(selectedRequiresPassword=false, 无密码无"保存"语义);
    //     ② 开机自动连接(wasAutoConnect=true, 用户未主动操作);
    //     ③ 串口预设直连(hasPreset_, CMD:WIFI / DTESTMODE 自动化流程)。
    if (selectedRequiresPassword && !wasAutoConnect && !hasPreset_) {
      state = WifiSelectionState::CONNECTED;
      requestUpdate();
      return;  // 停留成功页, 等用户按 Confirm/Back(Done) 再 onComplete
    }

    // 立刻完成: 由父界面启动 web server / 后续流程(不再弹"是否保存"询问 —— 连接成功即自动落盘)
    LOG_DBG("WIFI", "Connected successfully, recorded to NVS and completing");
    onComplete(true);
    return;
  }

  if (status == WL_CONNECT_FAILED || status == WL_NO_SSID_AVAIL) {
    LOG_DBG("WIFI", "CONNECT FAILED: SSID=%s status=%d (%s)", selectedSSID.c_str(), static_cast<int>(status),
            status == WL_NO_SSID_AVAIL ? "NO_SSID_AVAIL" : "CONNECT_FAILED");
    connectionError = tr(STR_ERROR_GENERAL_FAILURE);
    if (status == WL_NO_SSID_AVAIL) {
      connectionError = tr(STR_ERROR_NETWORK_NOT_FOUND);
    }
    if (autoConnecting) {
      handleAutoConnectFailure();
      return;
    }
    state = WifiSelectionState::CONNECTION_FAILED;
    requestUpdate();
    return;
  }

  // Check for timeout
  if (elapsed > timeoutMs) {
    WiFi.disconnect();
    LOG_DBG("WIFI", "TIMEOUT: SSID=%s elapsed=%lums > timeout=%lums lastStatus=%d", selectedSSID.c_str(), elapsed,
            timeoutMs, static_cast<int>(status));
    connectionError = tr(STR_ERROR_CONNECTION_TIMEOUT);
    if (autoConnecting) {
      handleAutoConnectFailure();
      return;
    }
    state = WifiSelectionState::CONNECTION_FAILED;
    requestUpdate();
    return;
  }
}

void WifiSelectionActivity::loop() {
  // Check scan progress
  if (state == WifiSelectionState::SCANNING) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      WiFi.scanDelete();
      onComplete(false);
      return;
    }
    if (autoConnecting && mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      autoConnecting = false;
      manualNetworkListRequested = true;
      requestUpdate();
    }
    processWifiScanResults();
    return;
  }

  // Check connection progress
  if (state == WifiSelectionState::CONNECTING || state == WifiSelectionState::AUTO_CONNECTING) {
    if (state == WifiSelectionState::AUTO_CONNECTING) {
      if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
        WiFi.disconnect();
        onComplete(false);
        return;
      }
      if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
        showNetworkListFromAutoConnect();
        return;
      }
    }
    checkConnectionStatus();
    return;
  }

  // Reached once the hidden-network SSID has been entered (and was non-empty).
  // [2026-10-15] 即使是"已保存过密码的隐藏网络"也改走密码框重输(与常规列表一致):
  //   用户重新输入密码 -> enteredPassword 覆盖 -> 连接成功后 recordConnectionSuccess 落盘新密码。
  //   空密码仍可连开放隐藏 AP(promptPasswordEntry 允许留空提交)。
  if (state == WifiSelectionState::HIDDEN_SSID_ENTRY) {
    promptPasswordEntry();
    return;
  }

  if (state == WifiSelectionState::PASSWORD_ENTRY) {
    // Reach here once password entry finished in subactivity
    attemptConnection();
    return;
  }

  // Handle forget prompt state (connection failed with saved credentials)
  if (state == WifiSelectionState::FORGET_PROMPT) {
    {
      const Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
      const auto height = renderer.getLineHeight(UI_12_FONT_ID);
      const int buttonY = screen.y + (screen.height - height * 3) / 2 + 80;
      constexpr int buttonWidth = 120;
      constexpr int buttonSpacing = 30;
      const int startX = screen.x + (screen.width - (buttonWidth * 2 + buttonSpacing)) / 2;
      int touchedOption = -1;
      const auto touch = mappedInput.colTouch(touchedOption, startX - 8, buttonWidth + buttonSpacing, 2, buttonY - 8,
                                              buttonY + height + 8, buttonWidth + 16);
      if (touch == MappedInputManager::RowTouch::Down) {
        if (forgetPromptSelection != touchedOption) {
          forgetPromptSelection = touchedOption;
          requestUpdate();
        }
        return;
      }
      if (touch == MappedInputManager::RowTouch::Tap) {
        forgetPromptSelection = touchedOption;
        // 忽略(Ignore): forgetPromptSelection==1 时不再删除已存凭证, 仅回列表(原 removeCredential 已移除)
        startWifiScan();
        return;
      }
    }

    if (mappedInput.wasPressed(MappedInputManager::Button::Up) ||
        mappedInput.wasPressed(MappedInputManager::Button::Left)) {
      if (forgetPromptSelection > 0) {
        forgetPromptSelection--;
        requestUpdate();
      }
    } else if (mappedInput.wasPressed(MappedInputManager::Button::Down) ||
               mappedInput.wasPressed(MappedInputManager::Button::Right)) {
      if (forgetPromptSelection < 1) {
        forgetPromptSelection++;
        requestUpdate();
      }
    } else if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      // 忽略(Ignore): forgetPromptSelection==1 不删除凭证, forgetPromptSelection==0(Cancel)同理;
      // 两者都仅回列表(原 removeCredential 破坏性删除已移除)
      startWifiScan();
    } else if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      // Skip forgetting, go back to network list
      startWifiScan();
    }
    return;
  }

  // [2026-10-14] connected state: encrypted 网络手动连接成功后停留本页(展示"已加入 Saved Networks
  //   并设为当前网络"提示), 用户按 Confirm 或 Back(Done) 才完成并回父界面。
  //   (历史上本状态不可达——成功即 onComplete; 现为 encrypted 成功页的常驻状态。)
  if (state == WifiSelectionState::CONNECTED) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Confirm) ||
        mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      onComplete(true);
    }
    return;
  }

  // Handle connection failed state
  if (state == WifiSelectionState::CONNECTION_FAILED) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Back) ||
        mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      // If we were auto-connecting or using a saved credential, offer to forget
      // the network
      if (autoConnecting || usedSavedPassword) {
        autoConnecting = false;
        state = WifiSelectionState::FORGET_PROMPT;
        forgetPromptSelection = 0;  // Default to "Cancel"
      } else {
        // Go back to network list on failure for non-saved credentials
        state = WifiSelectionState::NETWORK_LIST;
      }
      requestUpdate();
      return;
    }
  }

  // Handle network list state
  if (state == WifiSelectionState::NETWORK_LIST) {
    // Check for Back button to exit (cancel)
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      onComplete(false);
      return;
    }

    // Check for Confirm button to select network or rescan
    if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      if (!networks.empty()) {
        selectNetwork(selectedNetworkIndex);
      } else {
        startWifiScan();
      }
      return;
    }

    // 【2026-09-07】Left / Right 物理键改作"上一个/下一个 Wi-Fi", 由下面的 ButtonNavigator.onNext/onPrevious
    //   (绑 NavNext/NavPrevious) 接管; 故此处不再为 Left/Right 写特殊行为(原 Left=Forget / Right=Rescan 已移除)。
    //   重新扫描由 Confirm 键 + 空列表(或用户在后续 FORGET_PROMPT 里 Back) 触发。

    if (!networks.empty()) {
      const auto& metrics = UITheme::getInstance().getMetrics();
      Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
      const int contentTop =
          screen.y + metrics.topPadding + metrics.headerHeight + metrics.tabBarHeight + metrics.verticalSpacing;
      const int contentHeight = screen.height - contentTop - metrics.verticalSpacing * 2;
      int touchSel = static_cast<int>(selectedNetworkIndex);
      const auto listTouch =
          handleListTouch(touchSel, static_cast<int>(networks.size()), contentTop, contentHeight, false);
      if (listTouch != ListTouchResult::None) {
        selectedNetworkIndex = static_cast<size_t>(touchSel);
        if (listTouch == ListTouchResult::Activated) selectNetwork(selectedNetworkIndex);
        return;
      }

      const int pageItems = GUI.getListPageItems(contentHeight, false);
      const auto swipe = mappedInput.wasSwipe();
      if (swipe == MappedInputManager::SwipeDir::Up) {
        // 作用: turnListPage() —— 只翻视口, selectedIndex 保持不变(滑动后原选中项不动)。
        turnListPage(selectedNetworkIndex, static_cast<int>(networks.size()), pageItems, true);
        requestUpdate();
        return;
      }
      if (swipe == MappedInputManager::SwipeDir::Down) {
        // 作用: turnListPage() —— 只翻视口, selectedIndex 保持不变(滑动后原选中项不动)。
        turnListPage(selectedNetworkIndex, static_cast<int>(networks.size()), pageItems, false);
        requestUpdate();
        return;
      }
    }

    // Handle navigation
    buttonNavigator.onNext([this] {
      selectedNetworkIndex = ButtonNavigator::nextIndex(selectedNetworkIndex, networks.size());
      requestUpdate();
    });

    buttonNavigator.onPrevious([this] {
      selectedNetworkIndex = ButtonNavigator::previousIndex(selectedNetworkIndex, networks.size());
      requestUpdate();
    });
  }
}

int WifiSelectionActivity::getSignalLevel(const int32_t rssi) const {
  // RSSI(dBm, 越大越强) → 0~4 级阶梯条, 用于 drawSignalBars 决定画几根实心。
  //   level=4: ≥ -50 满格   level=3: ≥ -60 良好   level=2: ≥ -70 一般   level=1: < -70 极弱
  //   rssi==0 是占位条目(Add hidden network…), 视为 level=0 = 全空心。
  // 阈值与原 getSignalStrengthIndicator 的 "-50/-60/-70" 完全一致, 不改判定边界。
  if (rssi >= -50) return 4;
  if (rssi >= -60) return 3;
  if (rssi >= -70) return 2;
  if (rssi > 0)    return 1;  // 排除 rssi<=0 的占位条目(0 → level 0)
  return 0;
}

void WifiSelectionActivity::drawSignalBars(const int x, const int y, const int level) const {
  // 4 根阶梯矩形: 矮→高, 底部基线对齐; 高度 [5, 10, 15, 20] px = 差 5。
  // level 决定前几根画实心 (fillRect, 真=画黑), 余下画空心 1px 边框 (drawRect)。
  // 阶梯式升高 = 手机的"信号条"通用图示法; 4 段拉开 5px 差在 1bpp 屏上仍清晰可辨。
  constexpr int kBarWidth = 4;
  constexpr int kBarGap = 2;
  constexpr int kBarHeights[4] = {5, 10, 15, 20};
  // 信号条区域总高 = 最高 20, 垂直居中由调用方算好 y; 此处只按最高条的底基线对齐。
  const int baseY = y + (20 - kBarHeights[3]);
  int curX = x;
  for (int i = 0; i < 4; ++i) {
    const int h = kBarHeights[i];
    const int barY = baseY + (20 - h);  // 让每根底部贴在同一条基线上
    if (i < level) {
      // 实心 (画黑) ── fillRect(x, y, w, h, state=true 表示黑)
      renderer.fillRect(curX, barY, kBarWidth, h, true);
    } else {
      // 空心 1px 边框 ── drawRect(x, y, w, h, state=true)
      renderer.drawRect(curX, barY, kBarWidth, h, true);
    }
    curX += kBarWidth + kBarGap;
  }
}

void WifiSelectionActivity::render(RenderLock&&) {
  // Don't render if we're in a keyboard-entry state - we're just transitioning
  // from the keyboard subactivity back to the main activity
  if (state == WifiSelectionState::PASSWORD_ENTRY || state == WifiSelectionState::HIDDEN_SSID_ENTRY) {
    return;
  }

  renderer.clearScreen();

  auto& theme = UITheme::getInstance();
  auto metrics = theme.getMetrics();
  Rect screen = theme.getScreenSafeArea(renderer, true, false);

  // Draw header
  char countStr[32];
  snprintf(countStr, sizeof(countStr), tr(STR_NETWORKS_FOUND), realNetworkCount);
  GUI.drawHeader(renderer, Rect{screen.x, screen.y + metrics.topPadding, screen.width, metrics.headerHeight},
                 tr(STR_WIFI_NETWORKS), countStr);
  GUI.drawSubHeader(
      renderer,
      Rect{screen.x, screen.y + metrics.topPadding + metrics.headerHeight, screen.width, metrics.tabBarHeight},
      cachedMacAddress.c_str());

  switch (state) {
    case WifiSelectionState::AUTO_CONNECTING:
      renderConnecting(&screen, &metrics);
      break;
    case WifiSelectionState::SCANNING:
      renderConnecting(&screen, &metrics);  // Reuse connecting screen with different message
      break;
    case WifiSelectionState::NETWORK_LIST:
      renderNetworkList(&screen, &metrics);
      break;
    case WifiSelectionState::HIDDEN_SSID_ENTRY:
      // Transitioning to/from the SSID keyboard subactivity - nothing to draw
      break;
    case WifiSelectionState::CONNECTING:
      renderConnecting(&screen, &metrics);
      break;
    case WifiSelectionState::CONNECTED:
      renderConnected(&screen, &metrics);
      break;
    case WifiSelectionState::CONNECTION_FAILED:
      renderConnectionFailed(&screen, &metrics);
      break;
    case WifiSelectionState::FORGET_PROMPT:
      renderForgetPrompt(&screen, &metrics);
      break;
  }

  renderer.displayBuffer();
}

void WifiSelectionActivity::renderNetworkList(const Rect* screen, const ThemeMetrics* metrics) const {
  if (networks.empty()) {
    // No networks found or scan failed
    const auto height = renderer.getLineHeight(UI_12_FONT_ID);
    const auto top = screen->y + (screen->height - height) / 2;
    UITheme::drawCenteredText(renderer, *screen, UI_12_FONT_ID, top, tr(STR_NO_NETWORKS));
    UITheme::drawCenteredText(renderer, *screen, UI_12_FONT_ID, top + height + 10, tr(STR_PRESS_OK_SCAN));
  } else {
    // ── 手绘网络列表(绕开 drawList) ──
    // 原因: drawList 的 rowValue 只能接 std::string, 无法直接画 fillRect 阶梯条;
    //       自己循环每行可在行末右侧精确放一组阶梯矩形, 完全控制坐标。
    // 几何参数与 LyraTheme::drawList(向上)对齐: 选中行用 drawRoundedRect 描边(不填),
    //       >1 页时在屏右画滚动条, 字号沿用 UI_12(列表底栏档位)。
    int contentTop =
        screen->y + metrics->topPadding + metrics->headerHeight + metrics->tabBarHeight + metrics->verticalSpacing;
    int contentHeight = screen->height - contentTop - metrics->verticalSpacing * 2;
    const Rect listRect{screen->x, contentTop, screen->width, contentHeight};

    const int itemCount = static_cast<int>(networks.size());
    const int pageItems = std::max(1, contentHeight / metrics->listRowHeight);
    const int totalPages = (itemCount + pageItems - 1) / pageItems;
    const int pageStartIndex = listPageStart(selectedNetworkIndex, pageItems);
    const int rowH = metrics->listRowHeight;

    // 信号条几何参数(必须与 drawSignalBars 内部一致): barW=4, barGap=2 → 总宽 22px
    constexpr int kBarWidth = 4;
    constexpr int kBarGap = 2;
    constexpr int kBarAreaW = 4 * kBarWidth + 3 * kBarGap;  // = 22
    constexpr int kBarAreaH = 20;
    constexpr int kNameGap = 8;  // 网络名右端到信号条左端的最小间距

    // 行容器宽度: 与 drawList 一致, 有滚动条时也相应收紧
    const int hasScrollbar = (itemCount > pageItems);
    const int sbW = metrics->scrollBarWidth;
    const int sbRightOff = metrics->scrollBarRightOffset;
    const int itemW = listRect.width
                      - 2 * metrics->contentSidePadding
                      - (hasScrollbar ? sbW + sbRightOff : 0);
    const int itemX = listRect.x + metrics->contentSidePadding;

    // 行末信号条的右上角 x (留 contentSidePadding 安全边距)
    const int barsRightX = listRect.x + listRect.width - metrics->contentSidePadding;
    const int barsX = barsRightX - kBarAreaW;
    // 信号条垂直居中: (rowH - 20) / 2, 最大条高 20 与 drawSignalBars 的 kBarHeights[3] 一致
    const int barsY = listRect.y + (rowH - kBarAreaH) / 2;

    // 滚动条 (>1 页时): 与 LyraTheme 行为对齐, 1px 竖线 + 实心方块
    if (hasScrollbar) {
      const int sbX = listRect.x + listRect.width - sbRightOff;
      renderer.drawLine(sbX, listRect.y, sbX, listRect.y + listRect.height, true);
      const int sbH = (listRect.height * pageItems) / itemCount;
      const int curPage = selectedNetworkIndex / pageItems;
      const int sbY = listRect.y + ((listRect.height - sbH) * curPage) / std::max(1, totalPages - 1);
      renderer.fillRect(sbX - sbW, sbY, sbW, sbH, true);
    }

    // 渲染可视页内每一行
    const int titleLineH = renderer.getLineHeight(UI_12_FONT_ID);
    for (int i = pageStartIndex; i < itemCount && i < pageStartIndex + pageItems; ++i) {
      const int itemY = listRect.y + (i - pageStartIndex) * rowH;
      const int nameY = itemY + (rowH - titleLineH) / 2;
      const auto& net = networks[i];

      // 1. 选中行: 描边线框(无填充, 与 LyraTheme drawList 的选中样式一致, cornerRadius=12 对齐)
      if (i == selectedNetworkIndex) {
        renderer.drawRoundedRect(itemX, itemY, itemW, rowH, 1, 12, true);
      }

      // 2. 网络名合成: "+" = 已存密码, "*" = 加密, "Add hidden network..." 占位文本
      std::string title;
      if (net.isHiddenPlaceholder) {
        title = tr(STR_ADD_HIDDEN_NETWORK);
      } else {
        title = net.ssid;
        if (net.isEncrypted) title = "* " + title;
        if (net.hasSavedPassword) title = "+ " + title;
      }
      // 实时连上: 用 "Connected" 替换 ssid(行为与原版 rowValue 一致)
      const bool isConnected =
          !net.isHiddenPlaceholder && (WiFi.status() == WL_CONNECTED) && (WiFi.SSID().c_str() == net.ssid);
      if (isConnected) {
        title = tr(STR_CONNECTED);
      }

      // 3. 网络名(左侧): 限制最大宽度让出信号条空间
      const int titleMaxW = std::max(0, barsX - itemX - kNameGap);
      auto truncated = renderer.truncatedText(UI_12_FONT_ID, title.c_str(), titleMaxW);
      renderer.drawText(UI_12_FONT_ID, itemX, nameY, truncated.c_str(), true);

      // 4. 信号条(右侧): 占位条目无信号 → level=0 全空心; 真实 AP 用 getSignalLevel
      const int level = net.isHiddenPlaceholder ? 0 : getSignalLevel(net.rssi);
      drawSignalBars(barsX, barsY, level);
    }
  }

  // [2026-11-19 竖屏180 图例/提示带重叠修复] 图例 y 不再跟随 safeArea 底边:
  //   PortraitInverted 下 getScreenSafeArea 从【逻辑顶部】扣 buttonHintsHeight(UITheme.cpp:114),
  //   而 drawButtonHints 恒画在【逻辑底部】pageHeight - buttonHintsHeight —— 两者假设不一致,
  //   原算法把图例算到 y≈765, 正好撞进提示带 y=760~800, 中英文图例均与按键提示词叠成一团。
  //   改为按整屏高度减去提示带的绝对位置: 正常竖屏 y=725(与改前一致), 竖屏180 亦 y=725,
  //   两种方向都与提示带保持 35px 间隙, 中英文同理。
  const int legendY =
      renderer.getScreenHeight() - metrics->buttonHintsHeight - metrics->contentSidePadding - 15;
  GUI.drawHelpText(renderer, Rect{screen->x, legendY, screen->width, 20}, tr(STR_NETWORK_LEGEND));

  // ✅ [2026-09-07] 按钮位改为 Back / Connect / Left(上)/ Right(下):
  //   btn3=Left → 移到上一个 Wi-Fi, btn4=Right → 移到下一个 Wi-Fi
  //   (原 btn3=Forget / btn4=Retry 已移除, 改用 NavNext/NavPrevious 物理导航, 由 ButtonNavigator 解析)
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_CONNECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void WifiSelectionActivity::renderConnecting(const Rect* screen, const ThemeMetrics* metrics) const {
  constexpr int MAX_STATUS_LINES = 2;
  const auto height = renderer.getLineHeight(UI_12_FONT_ID);
  const auto top = screen->y + (screen->height - height) / 2;
  const int statusX = screen->x + metrics->contentSidePadding;
  const int statusWidth = screen->width - metrics->contentSidePadding * 2;

  if (state == WifiSelectionState::SCANNING) {
    const char* statusText = autoConnecting ? tr(STR_FINDING_SAVED_WIFI) : tr(STR_SCANNING);
    const Rect statusBounds{statusX, screen->y, statusWidth, screen->height};
    UITheme::drawCenteredWrappedText(renderer, statusBounds, UI_12_FONT_ID, statusText, MAX_STATUS_LINES);
    if (autoConnecting) {
      const auto labels = mappedInput.mapLabels(tr(STR_CANCEL), tr(STR_SHOW_NETWORKS), "", "");
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    }
  } else {
    const char* statusText = autoConnecting ? tr(STR_CONNECTING_SAVED_WIFI) : tr(STR_CONNECTING);
    const Rect statusBounds{statusX, screen->y, statusWidth, top - metrics->verticalSpacing - screen->y};
    UITheme::drawCenteredWrappedText(renderer, statusBounds, UI_12_FONT_ID, statusText, MAX_STATUS_LINES, true,
                                     EpdFontFamily::BOLD, UITheme::TextVerticalAlignment::BOTTOM);

    std::string ssidInfo = std::string(tr(STR_TO_PREFIX)) + selectedSSID;
    if (ssidInfo.length() > 25) {
      ssidInfo.replace(22, ssidInfo.length() - 22, "...");
    }
    UITheme::drawCenteredText(renderer, *screen, UI_12_FONT_ID, top, ssidInfo.c_str());
    if (autoConnecting) {
      const auto labels = mappedInput.mapLabels(tr(STR_CANCEL), tr(STR_SHOW_NETWORKS), "", "");
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    }
  }
}

void WifiSelectionActivity::renderConnected(const Rect* screen, const ThemeMetrics* metrics) const {
  // [2026-10-14] encrypted 网络连接成功页文案(用户要求): 把当前连接的 Wi-Fi 名称写进提示,
  //   完整语句 = Added "<ssid>" to Saved Networks and set as current Network
  //   (中文语义: 已把当前连接的 Wi-Fi <名称> 添加进 Saved Networks 并设置为 current Network)。
  //   整句超屏宽(UI_10 单行约 28 字符安全上限, 与本文件既有截断阈值一致), 分三行居中;
  //   ssid 超长截断加 "..."。[2026-11-16] 三段文案已迁入 i18n (STR_WIFI_ADDED_PREFIX/
  //   SUFFIX / SAVED_NETWORKS_SET_AS / CURRENT_NETWORK_LABEL), 中英均可本地化。
  const auto height = renderer.getLineHeight(UI_12_FONT_ID);
  const auto top = screen->y + (screen->height - height * 5) / 2;

  UITheme::drawCenteredText(renderer, *screen, UI_12_FONT_ID, top - 30, tr(STR_CONNECTED), true, EpdFontFamily::BOLD);

  std::string ssid = selectedSSID;
  if (ssid.length() > 14) {
    ssid.replace(11, ssid.length() - 11, "...");
  }
  UITheme::drawCenteredText(renderer, *screen, UI_12_FONT_ID, top + 10,
                            (std::string(tr(STR_WIFI_ADDED_PREFIX)) + ssid + tr(STR_WIFI_ADDED_SUFFIX)).c_str());
  UITheme::drawCenteredText(renderer, *screen, UI_12_FONT_ID, top + 40, tr(STR_WIFI_SAVED_NETWORKS_SET_AS));
  UITheme::drawCenteredText(renderer, *screen, UI_12_FONT_ID, top + 70, tr(STR_WIFI_CURRENT_NETWORK_LABEL));

  const std::string ipInfo = std::string(tr(STR_IP_ADDRESS_PREFIX)) + connectedIP;
  UITheme::drawCenteredText(renderer, *screen, UI_12_FONT_ID, top + 100, ipInfo.c_str());

  // Use centralized button hints
  const auto labels = mappedInput.mapLabels("", tr(STR_DONE), "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void WifiSelectionActivity::renderConnectionFailed(const Rect* screen, const ThemeMetrics* metrics) const {
  const auto height = renderer.getLineHeight(UI_12_FONT_ID);
  const auto top = screen->y + (screen->height - height * 2) / 2;

  UITheme::drawCenteredText(renderer, *screen, UI_12_FONT_ID, top - 20, tr(STR_CONNECTION_FAILED), true,
                            EpdFontFamily::BOLD);
  UITheme::drawCenteredText(renderer, *screen, UI_12_FONT_ID, top + 20, connectionError.c_str());

  // Use centralized button hints
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_DONE), "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void WifiSelectionActivity::renderForgetPrompt(const Rect* screen, const ThemeMetrics* metrics) const {
  const auto height = renderer.getLineHeight(NOTOSANS_12_FONT_ID);
  const auto top = screen->y + (screen->height - height * 3) / 2;

  UITheme::drawCenteredText(renderer, *screen, UI_12_FONT_ID, top - 40, tr(STR_FORGET_NETWORK), true,
                            EpdFontFamily::BOLD);

  std::string ssidInfo = std::string(tr(STR_NETWORK_PREFIX)) + selectedSSID;
  if (ssidInfo.length() > 28) {
    ssidInfo.replace(25, ssidInfo.length() - 25, "...");
  }
  UITheme::drawCenteredText(renderer, *screen, NOTOSANS_14_FONT_ID, top, ssidInfo.c_str());

  UITheme::drawCenteredText(renderer, *screen, NOTOSANS_12_FONT_ID, top + 40, tr(STR_FORGET_AND_REMOVE));

  // Draw Cancel/Forget network buttons
  const int buttonY = top + 80;
  constexpr int buttonWidth = 120;
  constexpr int buttonSpacing = 30;
  constexpr int totalWidth = buttonWidth * 2 + buttonSpacing;
  const int startX = screen->x + (screen->width - totalWidth) / 2;

  // Draw "Cancel" button
  if (forgetPromptSelection == 0) {
    std::string text = "[" + std::string(tr(STR_CANCEL)) + "]";
    renderer.drawText(UI_12_FONT_ID, startX, buttonY, text.c_str());
  } else {
    renderer.drawText(UI_12_FONT_ID, startX + 4, buttonY, tr(STR_CANCEL));
  }

  // Draw "Forget network" button
  if (forgetPromptSelection == 1) {
    std::string text = "[" + std::string(tr(STR_FORGET_BUTTON)) + "]";
    renderer.drawText(UI_12_FONT_ID, startX + buttonWidth + buttonSpacing, buttonY, text.c_str());
  } else {
    renderer.drawText(UI_12_FONT_ID, startX + buttonWidth + buttonSpacing + 4, buttonY, tr(STR_FORGET_BUTTON));
  }

  // Use centralized button hints
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void WifiSelectionActivity::onComplete(const bool connected) {
  ActivityResult result;
  result.isCancelled = !connected;
  if (connected) {
    // 把本次连上用的 enteredPassword 一并带回: 父界面 WifiSelectionActivity 退出(WiFi.mode(WIFI_OFF) 关射频)
    //   后会借它重连, 这样即便用户"仅本次输入、未保存"的密码也能重连成功(详见 WifiResult.password 注释)。
    result.data = WifiResult{true, selectedSSID, connectedIP, enteredPassword};
  }
  setResult(std::move(result));
  finish();
}
