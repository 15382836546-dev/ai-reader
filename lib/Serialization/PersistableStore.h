#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Logging.h>
#include <Preferences.h>  // ESP32 NVS 键值存储(内部 flash, 不依赖 SD 卡), 供设置等小配置持久化

#include <mutex>
#include <string>

/**
 * @brief Non-template core of PersistableStore.
 *
 * All ArduinoJson parse/serialize machinery is instantiated once here (in
 * PersistableStore.cpp) instead of in every store's translation unit. GCC
 * emits the JSON serializer/parser templates as local .isra clones per TU
 * (~0.5KB each), so keeping serializeJson/deserializeJson out of the stores
 * is what makes the abstraction flash-neutral.
 */
class PersistableStoreBase {
 protected:
  PersistableStoreBase() = default;
  ~PersistableStoreBase() = default;

  // Serializes saveToFile/loadFromFile against each other across FreeRTOS
  // tasks, so the JSON snapshot cannot tear mid-serialize and two concurrent
  // saves cannot write their documents out of order. Concurrent saves are
  // reachable: the web server task saves settings while the main task can too.
  //
  // It is deliberately held across the SD write. That is safe only because the
  // read path does NOT take it — derived stores build their snapshots (e.g.
  // CrossPointSettings::statusBarSpec) unlocked. If you ever lock this mutex on
  // a read path, you put it on the render path and stall rendering behind SD
  // I/O, and you create a storeMutex/storageMutex ordering hazard. Don't.
  mutable std::mutex storeMutex;

  // fromJson() implementations call this (instead of saveToFile()) when the
  // on-disk JSON used a legacy shape that was upgraded in memory.
  // loadFromFile() performs the save after releasing storeMutex; calling
  // saveToFile() from inside fromJson() would deadlock on storeMutex.
  void requestResave() { resaveRequested = true; }

  bool resaveRequested = false;

 public:
  // Public so non-store JSON files (e.g. per-book bookmarks) can reuse them
  // instead of instantiating serializeJson/deserializeJson in their own TU —
  // that per-TU duplication is exactly what this class exists to prevent.

  // Serializes doc and writes it to path (ensures the parent directory exists). Logs on failure.
  static bool writeDocToFile(const char* path, const JsonDocument& doc);

  // Reads path and parses it into doc. Returns false silently when the file
  // does not exist (expected on first boot); logs on read/parse failure.
  static bool readDocFromFile(const char* path, JsonDocument& doc);

  // NVS 后端: 把 doc 序列化成的 JSON 字符串写入 NVS 命名空间 ns 的 key。
  // 用于"内容不多"的配置(如设置)——存内部 flash、与 SD 卡无关、断电图省心。
  static bool writeDocToNvs(const char* ns, const char* key, const JsonDocument& doc);

  // NVS 后端: 从 NVS 命名空间 ns 的 key 读取 JSON 字符串并解析进 doc。
  // NVS 中无该键(首次启动/尚未写入)时返回 false(非错误)。
  static bool readDocFromNvs(const char* ns, const char* key, JsonDocument& doc);

 protected:
  /**
   * Helper function for extracting an obfuscated password from a JSON value.
   * Accepts JsonVariantConst so callers can pass either a whole JsonDocument
   * or a JsonObject element (e.g. inside an array iteration).
   * If the decoded password requires a resave (e.g. from plaintext fallback), `needsResave` is set to true.
   */
  static std::string extractPassword(JsonVariantConst doc, bool& needsResave);
};

/**
 * @brief Base class for persistable singletons using CRTP.
 *
 * Derived classes must provide:
 * - A private default constructor
 * - friend class PersistableStore<Derived>;
 * - static const char* getFilePath();
 * - void toJson(JsonDocument& doc) const;
 * - bool fromJson(JsonVariantConst doc);
 *
 * Note for implementers: read string values as `const char*` (e.g.
 * `obj["name"] | ""`), never as `| std::string("")` — ArduinoJson's
 * std::string converter drags a per-TU copy of the whole JSON serializer
 * into flash via its serializeJson fallback.
 *
 * Concurrency: saveToFile/loadFromFile lock storeMutex, so toJson/fromJson
 * always run under it. fromJson must signal legacy-shape upgrades with
 * requestResave(), never by calling saveToFile() directly (deadlock).
 */
template <typename T>
class PersistableStore : public PersistableStoreBase {
 protected:
  PersistableStore() = default;
  ~PersistableStore() = default;

 public:
  // Delete copy constructor and assignment
  PersistableStore(const PersistableStore&) = delete;
  PersistableStore& operator=(const PersistableStore&) = delete;

  static T& getInstance() {
    static T instance;
    return instance;
  }

  // 持久化后端选择: 默认走 SD 文件; 派生类把 kPersistToNvs 置 true 即改存 NVS
  // (仅适合体积小的配置, 见 CrossPointSettings)。
  //
  // ⚠️ 这里必须是 false(逐类 opt-in), 绝不能改成 true 做「全量改 NVS」:
  //   1) 名字查找: 派生类 T 未声明 kPersistToNvs 时, T::kPersistToNvs 会沿继承链
  //      取到基类这个值。置 true 会让【所有】派生类都进 NVS 分支, 于是要求每个
  //      store 都有 getNvsNamespace()/getNvsKey(), 缺失的直接编译失败。
  //      置 false 时 NVS 分支被 if constexpr 丢弃、不实例化, 故未改造的 store 不受影响。
  //   2) 容量: NVS 单键上限 ~1984B(PersistableStore.cpp 用 prefs.putString)。
  //      RecentBooksStore(10 条约 2.5KB) 与 OpdsServerStore(无上界列表) 放不下。
  static constexpr bool kPersistToNvs = false;

  bool saveToFile() const {
    std::lock_guard<std::mutex> lock(storeMutex);
    JsonDocument doc;
    static_cast<const T*>(this)->toJson(doc);
    if constexpr (T::kPersistToNvs) {
      return writeDocToNvs(T::getNvsNamespace(), T::getNvsKey(), doc);
    } else {
      return writeDocToFile(T::getFilePath(), doc);
    }
  }

  bool loadFromFile() {
    bool ok;
    bool doResave;
    {
      std::lock_guard<std::mutex> lock(storeMutex);
      resaveRequested = false;
      JsonDocument doc;
      if constexpr (T::kPersistToNvs) {
        // 以 NVS 为唯一持久化源, 不再回退 SD 文件(去掉 settings.json 兜底迁移):
        //   - NVS 有值  → fromJson 读入;
        //   - NVS 为空(首启 / 被 esptool 擦除) → 直接返回 false, 调用方保留代码默认值(成员初始化器),
        //     不会再去读 SD 上的旧 settings.json, 避免「擦 NVS 后设置又被 SD 备份迁回」的问题。
        if (!readDocFromNvs(T::getNvsNamespace(), T::getNvsKey(), doc)) {
          return false;
        }
        ok = static_cast<T*>(this)->fromJson(doc.as<JsonVariantConst>());
      } else {
        if (!readDocFromFile(T::getFilePath(), doc)) {
          return false;
        }
        ok = static_cast<T*>(this)->fromJson(doc.as<JsonVariantConst>());
      }
      // Read the flag under the lock that guards the fromJson() that set it.
      doResave = resaveRequested;
      resaveRequested = false;
    }
    // Deliberately outside the lock: saveToFile() takes storeMutex itself.
    if (ok && doResave && !saveToFile()) {
      LOG_ERR("PERSIST", "Failed to resave %s after format update", T::getFilePath());
    }
    return ok;
  }
};
