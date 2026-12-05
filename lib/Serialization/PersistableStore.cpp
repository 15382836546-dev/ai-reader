#include "PersistableStore.h"

#include <HalStorage.h>
#include <Logging.h>
#include <ObfuscationUtils.h>
#include <Preferences.h>  // ESP32 NVS 键值存储(内部 flash, 不依赖 SD 卡)

bool PersistableStoreBase::writeDocToFile(const char* path, const JsonDocument& doc) {
  // 从完整路径反推父目录并 mkdir(pFlag=true 递归创建), 不再写死 /.crosspoint。
  // 否则 recent.json 改到 /.ai-reader 后, 父目录不存在会导致 writeFile 失败。
  int lastSlash = -1;
  for (int i = 0; path[i] != '\0'; ++i) {
    if (path[i] == '/') lastSlash = i;
  }
  if (lastSlash > 0) {
    std::string dir(path, static_cast<size_t>(lastSlash));  // 取首个 '/' 到末个 '/' 之间的目录部分
    Storage.mkdir(dir.c_str());
  }
  String json;
  serializeJson(doc, json);
  if (!Storage.writeFile(path, json)) {
    LOG_ERR("PERSIST", "Failed to write %s", path);
    return false;
  }
  return true;
}

bool PersistableStoreBase::readDocFromFile(const char* path, JsonDocument& doc) {
  if (!Storage.exists(path)) {
    return false;  // Expected on first boot — not an error.
  }
  String json = Storage.readFile(path);
  if (json.isEmpty()) {
    LOG_ERR("PERSIST", "Failed to read %s (empty)", path);
    return false;
  }
  auto error = deserializeJson(doc, json);
  if (error) {
    LOG_ERR("PERSIST", "JSON parse error in %s: %s", path, error.c_str());
    return false;
  }
  return true;
}

std::string PersistableStoreBase::extractPassword(JsonVariantConst doc, bool& needsResave) {
  bool ok = false;
  std::string pass = obfuscation::deobfuscateFromBase64(doc["password_obf"] | "", &ok);
  if (!ok) {
    // Deobfuscation failed — fall back to legacy plaintext password.
    pass = doc["password"] | "";
    if (!pass.empty()) needsResave = true;
  }
  // A successfully decoded empty string is a legitimate value; preserve as-is.
  return pass;
}

bool PersistableStoreBase::writeDocToNvs(const char* ns, const char* key, const JsonDocument& doc) {
  String json;
  serializeJson(doc, json);  // 复用本 TU 已实例化的 JSON 序列化器
  Preferences prefs;
  if (!prefs.begin(ns, false)) {
    LOG_ERR("PERSIST", "Failed to open NVS namespace '%s'", ns);
    return false;
  }
  // NVS 单键值上限 ~1984 字节; 设置类 JSON 通常 <1KB, 绰绰有余。
  const bool ok = prefs.putString(key, json);
  prefs.end();
  if (!ok) {
    LOG_ERR("PERSIST", "Failed to write NVS %s/%s (blob size=%u, 上限~1984B)", ns, key, (unsigned)json.length());
    return false;
  }
  LOG_DBG("PERSIST", "writeDocToNvs  %s/%s,%s", ns, key,json.c_str());
  return true;
}

bool PersistableStoreBase::readDocFromNvs(const char* ns, const char* key, JsonDocument& doc) {
  Preferences prefs;
  if (!prefs.begin(ns, true)) {
    LOG_ERR("PERSIST", "Failed to open NVS namespace '%s'", ns);
    return false;
  }
  const String json = prefs.getString(key, "");
  prefs.end();
  if (json.isEmpty()) {
    return false;  // 首次启动/尚未写入: 非错误
  }
  const auto error = deserializeJson(doc, json);  // 复用本 TU 已实例化的 JSON 解析器
  if (error) {
    LOG_ERR("PERSIST", "JSON parse error from NVS %s/%s: %s", ns, key, error.c_str());
    return false;
  }
  return true;
}
