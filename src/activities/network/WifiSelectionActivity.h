#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

struct Rect;
struct ThemeMetrics;
struct WifiCredential;

// Structure to hold WiFi network information
struct WifiNetworkInfo {
  std::string ssid;
  int32_t rssi;
  bool isEncrypted;
  bool hasSavedPassword;             // Whether we have saved credentials for this network
  bool isHiddenPlaceholder = false;  // Synthetic "Add hidden network..." list entry
};

// WiFi selection states
enum class WifiSelectionState {
  AUTO_CONNECTING,    // Trying to connect to the last known network
  SCANNING,           // Scanning for networks
  NETWORK_LIST,       // Displaying available networks
  HIDDEN_SSID_ENTRY,  // Entering SSID for a hidden network
  PASSWORD_ENTRY,     // Entering password for selected network
  CONNECTING,         // Attempting to connect
  CONNECTED,          // Successfully connected
  CONNECTION_FAILED,  // Connection failed
  FORGET_PROMPT       // Asking user if they want to forget the network
};

/**
 * WifiSelectionActivity is responsible for scanning WiFi APs and connecting to them.
 * It will:
 * - Enter scanning mode on entry
 * - List available WiFi networks
 * - Allow selection and launch KeyboardEntryActivity for password if needed
 * - Save the password if requested
 * - Call onComplete callback when connected or cancelled
 *
 * The onComplete callback receives true if connected successfully, false if cancelled.
 */
class WifiSelectionActivity final : public Activity {
  ButtonNavigator buttonNavigator;

  WifiSelectionState state = WifiSelectionState::SCANNING;
  size_t selectedNetworkIndex = 0;
  std::vector<WifiNetworkInfo> networks;
  // Number of real (scanned) networks, excluding the synthetic hidden-network entry
  size_t realNetworkCount = 0;

  // Selected network for connection
  std::string selectedSSID;
  bool selectedRequiresPassword = false;

  // Connection result
  std::string connectedIP;
  std::string connectionError;

  // Password to potentially save (from keyboard or saved credentials)
  std::string enteredPassword;

  // Cached MAC address string for display
  std::string cachedMacAddress;

  // Whether network was connected using a saved password (skip save prompt)
  bool usedSavedPassword = false;

  // Whether to attempt auto-connect on entry
  const bool allowAutoConnect;

  // Whether we are attempting to auto-connect or auto-scan saved networks.
  bool autoConnecting = false;

  // True when the user stopped auto-connect and asked to see the scan result.
  bool manualNetworkListRequested = false;

  // 外部预设凭据(main.cpp CMD:WIFI 下发): 非空则 onEnter 跳过扫描/列表, 直接进入 CONNECTING 连接
  std::string presetSsid_;
  std::string presetPassword_;
  bool hasPreset_ = false;

  // Saved SSIDs already attempted during the current auto-connect session.
  std::vector<std::string> autoAttemptedSsids;

  // Forget prompt selection (0 = Yes, 1 = No)
  int forgetPromptSelection = 0;

  // Connection timeout
  // 【2026-08-15】原 15000/7000ms 对本机弱 2.4G 信号偏短: 关联+DHCP 常 >7s,
  //   自动连接(7s)极易在拿到 IP 前超时 -> 永远连不上(用户反馈"总是失败")。上调到 30s/20s 观察。
  static constexpr unsigned long CONNECTION_TIMEOUT_MS = 30000;
  static constexpr unsigned long AUTO_CONNECTION_TIMEOUT_MS = 20000;
  unsigned long connectionStartTime = 0;

  // 诊断用: 连接状态日志去抖, 避免 loop 每次都打印刷屏
  int lastLoggedWifiStatus_ = -1;       // 上一次打印的 wl_status_t(用 int 存, 头文件无需引 WiFi.h)
  unsigned long lastStatusLogMs_ = 0;   // 上一次打印时间戳, 限频 1s

  void renderNetworkList(const Rect* screen, const ThemeMetrics* metrics) const;
  void renderPasswordEntry(const Rect* screen, const ThemeMetrics* metrics) const;
  void renderConnecting(const Rect* screen, const ThemeMetrics* metrics) const;
  void renderConnected(const Rect* screen, const ThemeMetrics* metrics) const;
  void renderConnectionFailed(const Rect* screen, const ThemeMetrics* metrics) const;
  void renderForgetPrompt(const Rect* screen, const ThemeMetrics* metrics) const;

  void startWifiScan(bool autoScan = false);
  void processWifiScanResults();
  void appendHiddenNetworkEntry();
  void selectNetwork(int index);
  void promptHiddenSsid();
  void promptPasswordEntry();
  void attemptConnection();
  void checkConnectionStatus();
  bool tryAutoConnectCredential(const WifiCredential& cred);
  bool tryNextSavedNetworkFromScan();
  void handleAutoConnectFailure();
  void showNetworkListFromAutoConnect();
  bool hasAttemptedAutoSsid(const std::string& ssid) const;
  // 作用: RSSI → 信号级数 0~4。 0 = 无信号(占位条目或空, 全画空心); 1..4 对应 very weak..excellent。
  // 入参: rssi —— 来自 WiFi.RSSI() 的 dBm 值；rssi==0 (合成条目) 视为 0 级。
  // 返回: 0..4, 4 表示满格(画 4 根实心), 0 表示无信号(画 4 根空心)。
  [[nodiscard]] int getSignalLevel(int32_t rssi) const;
  // 作用: 在 (x, y) 处画一组 4 根阶梯信号条, 矮→高排列; level 决定前几根画实心, 余下画空心。
  // 入参: x / y —— 信号条矩形左上角坐标; level —— 0..4 (见 getSignalLevel)。
  void drawSignalBars(int x, int y, int level) const;

  void onComplete(bool connected);

 public:
  explicit WifiSelectionActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, bool autoConnect = true)
      : Activity("WifiSelection", renderer, mappedInput), allowAutoConnect(autoConnect) {}
  // 【作用】注入外部预设的 Wi-Fi 账号/密码(供 main.cpp CMD:WIFI 直接连接用)。
  // 【入参】ssid —— 网络名(空则视为无效, 不设置 hasPreset_); password —— 密码(可空, 表示开放网络)。
  void setPresetCredentials(const char* ssid, const char* password);
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
};
