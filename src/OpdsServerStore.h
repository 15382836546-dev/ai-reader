#pragma once
#include <ArduinoJson.h>
#include <PersistableStore.h>

#include <string>
#include <vector>

struct OpdsServer {
  std::string name;
  std::string url;
  std::string username;
  std::string password;  // Plaintext in memory; obfuscated with hardware key on disk
};

/**
 * Singleton class for storing OPDS server configurations on the SD card.
 * Passwords are XOR-obfuscated with the device's unique hardware MAC address
 * and base64-encoded before writing to JSON.
 */
class OpdsServerStore : public PersistableStore<OpdsServerStore> {
 private:
  std::vector<OpdsServer> servers;

  static constexpr size_t MAX_SERVERS = 8;

  OpdsServerStore() = default;

  friend class PersistableStore<OpdsServerStore>;

 public:
  static const char* getFilePath() { return "/.aireader/opds.json"; }

  // 【2026-09-01】OPDS 服务器配置持久化改存 NVS(内部 flash, 与 SD 卡无关)。
  // 【作用】让本 store 走 PersistableStore 的 NVS 分支(writeDocToNvs/readDocFromNvs)。
  // 【入参】无; 为 PersistableStore<T> 通过 CRTP 在 if constexpr 中读取的编译期开关与键名。
  // 【返回值】kPersistToNvs=true 走 NVS; ns="crosspoint" 与设置/凭据/WiFi 同命名空间, key="opds" 不冲突。
  // 【容量】最多 8 条服务器(name+url+user+混淆后密码), 典型 <1KB, 远低于 NVS 单键 ~1984B 上限。
  // 【频率】仅设置界面增删改服务器时落盘(OpdsSettingsActivity / CrossPointWebServer), 非高频。
  // 【兼容性】NVS 为唯一权威源, 旧 /.aireader/opds.json 不再读取(首次切换后需重新添加, 通常仅几条)。
  static constexpr bool kPersistToNvs = true;
  static const char* getNvsNamespace() { return "crosspoint"; }
  static const char* getNvsKey() { return "opds"; }

  void toJson(JsonDocument& doc) const;
  bool fromJson(JsonVariantConst doc);

  bool addServer(const OpdsServer& server);
  bool updateServer(size_t index, const OpdsServer& server);
  bool removeServer(size_t index);

  // 【作用】恢复出厂时清空全部 OPDS 服务器: 内存列表置空, 并写回 NVS("crosspoint"/"opds")空列表。
  //        NvsStore::clearAll() 只清同命名空间下的 "wifi" 键, 够不着 "opds", 故需独立清除。
  bool clear();

  const std::vector<OpdsServer>& getServers() const { return servers; }
  const OpdsServer* getServer(size_t index) const;
  size_t getCount() const { return servers.size(); }
  bool hasServers() const { return !servers.empty(); }
};

#define OPDS_STORE OpdsServerStore::getInstance()
