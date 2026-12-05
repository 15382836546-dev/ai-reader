#pragma once
#include <ArduinoJson.h>
#include <PersistableStore.h>

#include <cstdint>
#include <string>

// Document matching method for KOReader sync
enum class DocumentMatchMethod : uint8_t {
  FILENAME = 0,  // Match by filename (simpler, works across different file sources)
  BINARY = 1,    // Match by partial MD5 of file content (more accurate, but files must be identical)
};

// How manual "Sync Progress" resolves differences after fetching remote progress.
enum class KOReaderSyncBehavior : uint8_t {
  ASK_EVERY_TIME = 0,  // Preserve legacy behavior: always show Apply/Upload choices.
  SMART = 1,           // Auto-resolve simple cases using furthest progress.
};

/**
 * Singleton class for storing KOReader sync credentials on the SD card.
 * Passwords are XOR-obfuscated with the device's unique hardware MAC address
 * and base64-encoded before writing to JSON (not cryptographically secure,
 * but prevents casual reading and ties credentials to the specific device).
 */

class KOReaderCredentialStore : public PersistableStore<KOReaderCredentialStore> {
 private:
  std::string username;
  std::string password;
  std::string serverUrl;                                            // Custom sync server URL (empty = default)
  DocumentMatchMethod matchMethod = DocumentMatchMethod::FILENAME;  // Default to filename for compatibility
  bool sendMetadata = false;                                        // Send document metadata with progress sync
  KOReaderSyncBehavior syncBehavior = KOReaderSyncBehavior::SMART;

  // Private constructor for singleton
  KOReaderCredentialStore() = default;
  ~KOReaderCredentialStore() = default;

  friend class PersistableStore<KOReaderCredentialStore>;

 public:
  static const char* getFilePath() { return "/.aireader/koreader.json"; }

  // 【2026-09-01】凭证持久化改存 NVS(内部 flash, 与 SD 卡无关)。
  // 【作用】让本 store 走 PersistableStore 的 NVS 分支(writeDocToNvs/readDocFromNvs)。
  // 【入参】无; 为 PersistableStore<T> 通过 CRTP 在 if constexpr 中读取的编译期开关与键名。
  // 【返回值】kPersistToNvs=true 表示走 NVS; ns/key 定位 NVS 中的唯一键("crosspoint"/"koreader")。
  // 【容量】内容仅 username + 混淆后 password(base64) + serverUrl + 3 个枚举/开关,
  //         典型 200~400 字节, 远低于 NVS 单键 ~1984 字节上限(PersistableStore.cpp 用 prefs.putString)。
  // 【频率】仅设置界面改动凭据/URL 时落盘(见 KOReaderSettingsActivity.cpp、SettingsList.h),
  //         非高频路径, 写入内部 flash 无磨损顾虑。
  // 【兼容性】已在 SD 上存过的 /.aireader/koreader.json 不再读取(NVS 为唯一权威源), 首次切换后需重设一次。
  static constexpr bool kPersistToNvs = true;
  static const char* getNvsNamespace() { return "crosspoint"; }  // 与 CrossPointSettings/WifiCredentialStore 同命名空间, 键不同不冲突
  static const char* getNvsKey() { return "koreader"; }

  void toJson(JsonDocument& doc) const;
  bool fromJson(JsonVariantConst doc);

  // Credential management
  void setCredentials(const std::string& user, const std::string& pass);
  const std::string& getUsername() const { return username; }
  const std::string& getPassword() const { return password; }

  // Get MD5 hash of password for API authentication
  std::string getMd5Password() const;

  // Check if credentials are set
  bool hasCredentials() const;

  // Clear credentials
  void clearCredentials();

  // Server URL management
  void setServerUrl(const std::string& url);
  const std::string& getServerUrl() const { return serverUrl; }

  // Get base URL for API calls (with http:// normalization if no protocol, falls back to default)
  std::string getBaseUrl() const;

  // Document matching method
  void setMatchMethod(DocumentMatchMethod method);
  DocumentMatchMethod getMatchMethod() const { return matchMethod; }

  // Send metadata setting
  void setSendMetadata(bool enabled);
  bool getSendMetadata() const { return sendMetadata; }

  // Sync behavior
  void setSyncBehavior(KOReaderSyncBehavior behavior);
  KOReaderSyncBehavior getSyncBehavior() const { return syncBehavior; }
};

// Helper macro to access credential store
#define KOREADER_STORE KOReaderCredentialStore::getInstance()
