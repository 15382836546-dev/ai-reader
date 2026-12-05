#pragma once

#include <PersistableStore.h>  // PersistableStoreBase: 复用 extractPassword / readDocFromFile 静态辅助 + storeMutex

#include <ArduinoJson.h>
#include <Preferences.h>  // ESP32 NVS 键值存储(内部 flash, 不依赖 SD 卡)

#include <mutex>
#include <string>
#include <vector>

struct WifiCredential {
  std::string ssid;
  std::string password;  // 明文驻留内存; 落 NVS 时仍按原格式做 MAC 混淆 + base64(兼容老数据, 且 NVS 不可拔, 安全性已足够)
};

/**
 * Wi-Fi 凭据存储。
 * 【2026-08-13 由 SD 文件改为 NVS】
 *   原实现继承 PersistableStore<WifiCredentialStore>, 把 /.crosspoint/wifi.json 写 SD 卡;
 *   本设备 SD 卡偶发 0x107 超时, 且连接路径会从后台 pthread 读 SD → FATFS 并发 → LoadStoreAlignment 崩溃。
 *   现改为存 NVS(内部 flash 键值库, 与 SD 无关): 凭据小量(≤8 条), NVS 单 blob 上限 ~1984B 绰绰有余。
 *   公开 API(load/save/addCredential/removeCredential/findCredential/getCredentials/
 *   hasSavedCredential/setLastConnectedSsid/getLastConnectedSsid/clearAll)保持不变, 调用方零改动。
 *   首启兼容: 若 NVS 为空但 SD 上 /.crosspoint/wifi.json 存在, 自动迁移进 NVS(用户不丢已存网络)。
 */
class WifiCredentialStore : public PersistableStoreBase {
 private:
  std::vector<WifiCredential> credentials;
  std::string lastConnectedSsid;

  static constexpr size_t MAX_NETWORKS = 8;
  static constexpr const char* kNvsNamespace = "crosspoint";  // NVS 命名空间(与 NvsStore 的 "crosspt" 不同, 不冲突)
  static constexpr const char* kNvsKey = "wifi";              // 凭据 JSON 存于此 key

  WifiCredentialStore() = default;

 public:
  static WifiCredentialStore& getInstance() {
    static WifiCredentialStore instance;
    return instance;
  }
  WifiCredentialStore(const WifiCredentialStore&) = delete;
  WifiCredentialStore& operator=(const WifiCredentialStore&) = delete;

  void toJson(JsonDocument& doc) const;
  bool fromJson(JsonVariantConst doc);

  // 【作用】从 NVS("crosspoint"/"wifi")读取凭据 JSON 并解析进内存单例。
  //        首启兼容: NVS 为空且 SD 上 /.crosspoint/wifi.json 存在 → 先迁移进 NVS 再读。
  //        全程持 storeMutex(基类), 故 Web 任务/主任务并发读写安全。
  // 【入参】无。【返回值】bool —— true=读取/迁移成功(空也属正常首启); false=JSON 解析失败(极少见)。
  bool load();
  // 【作用】把内存凭据序列化为 JSON 字符串写入 NVS("crosspoint"/"wifi")。
  // 【入参】无。【返回值】bool —— true=写成功。
  bool save();

  // Credential management
  bool addCredential(const std::string& ssid, const std::string& password);
  // 【作用】连接成功落地: 把"本次成功连上的 Wi-Fi"去重写进 NVS(savednetworklist)。
  //   去重规则: ssid 已存在且 password 一致 -> 不重写(避免无意义 NVS 写);
  //             ssid 已存在但 password 不同   -> 更新密码并写;
  //             ssid 不存在                   -> 新增(已满 8 条则按 addCredential 语义拒绝新增, 仅更新 lastConnectedSsid);
  //   无论上述哪种, 都会把 ssid 设为 lastConnectedSsid(下次自动重连/连接优先使用)。
  //   与 addCredential 的区别: 本函数带"ssid+pwd 同时一致则不写"的去重, 专供"连接成功"路径调用,
  //   避免每次连上同一网络都触发一次 NVS 写。
  // 【入参】ssid —— 刚成功连上的网络名(空则直接返回 false); password —— 该网络密码(开放网络可空)。
  // 【返回值】bool —— true=已落地(无变化或已写入); false=ssid 为空(非法)。
  bool recordConnectionSuccess(const std::string& ssid, const std::string& password);
  bool removeCredential(const std::string& ssid);
  const WifiCredential* findCredential(const std::string& ssid) const;
  const std::vector<WifiCredential>& getCredentials() const { return credentials; }
  bool hasSavedCredential(const std::string& ssid) const;
  void setLastConnectedSsid(const std::string& ssid);
  const std::string& getLastConnectedSsid() const;
  void clearLastConnectedSsid();
  void clearAll();

 private:
  // 持锁版 save(load/save 已持 storeMutex, 内部调用不再加锁, 防递归死锁)。
  bool save_locked();
  // 持锁版迁移: 读 SD 旧 wifi.json → 装进内存 → save_locked() 写 NVS。返回 true=确有旧文件并已迁移。
  bool migrateFromSd_locked();
};

// Helper macro to access credentials store
#define WIFI_STORE WifiCredentialStore::getInstance()
