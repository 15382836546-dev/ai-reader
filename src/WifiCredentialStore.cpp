#include "WifiCredentialStore.h"

#include <Arduino.h>
#include <Logging.h>
#include <ObfuscationUtils.h>

#include <algorithm>

void WifiCredentialStore::toJson(JsonDocument& doc) const {
  doc["lastConnectedSsid"] = lastConnectedSsid;

  JsonArray arr = doc["credentials"].to<JsonArray>();
  for (const auto& cred : credentials) {
    JsonObject obj = arr.add<JsonObject>();
    obj["ssid"] = cred.ssid;
    obj["password_obf"] = obfuscation::obfuscateToBase64(cred.password);
  }
}

bool WifiCredentialStore::fromJson(JsonVariantConst doc) {
  lastConnectedSsid = doc["lastConnectedSsid"] | "";

  credentials.clear();
  JsonArrayConst arr = doc["credentials"].as<JsonArrayConst>();
  credentials.reserve(std::min(arr.size(), MAX_NETWORKS));
  bool needsResave = false;

  for (JsonObjectConst obj : arr) {
    if (credentials.size() >= MAX_NETWORKS) break;
    WifiCredential cred;
    cred.ssid = obj["ssid"] | "";
    cred.password = extractPassword(obj, needsResave);
    credentials.push_back(cred);
  }

  LOG_DBG("WCS", "Loaded %zu WiFi credentials from NVS", credentials.size());

  if (needsResave) {
    requestResave();  // 旧格式(明文)升级: 由 load() 末尾统一重写 NVS
  }

  return true;
}

bool WifiCredentialStore::load() {
  std::lock_guard<std::mutex> lk(storeMutex);  // 基类 storeMutex: Web 任务/主任务并发读写安全

  Preferences prefs;
  prefs.begin(kNvsNamespace, /*readOnly=*/true);
  String blob = prefs.getString(kNvsKey);
  prefs.end();

  if (blob.isEmpty()) {
    // 首启兼容: SD 上有旧 /.crosspoint/wifi.json → 迁移进 NVS(用户不丢已存网络)
    if (migrateFromSd_locked()) {
      prefs.begin(kNvsNamespace, /*readOnly=*/true);
      blob = prefs.getString(kNvsKey);
      prefs.end();
    }
  }
  if (blob.isEmpty()) {
    credentials.clear();
    lastConnectedSsid.clear();
    return true;  // 无凭据属正常(首次启动)
  }

  JsonDocument doc;
  if (deserializeJson(doc, blob.c_str()) != DeserializationError::Ok) {
    LOG_ERR("WCS", "NVS wifi blob JSON parse failed");
    return false;
  }

  resaveRequested = false;
  const bool ok = fromJson(doc.as<JsonVariantConst>());
  if (ok && resaveRequested) {
    resaveRequested = false;
    save_locked();  // 旧格式升级后重写 NVS
  }
  return ok;
}

// 【作用】持锁版写 NVS: 把内存凭据序列化成 JSON 字符串存进 "crosspoint"/"wifi"。
//       调用方须已持 storeMutex(防递归死锁), 故本函数不再加锁。
bool WifiCredentialStore::save_locked() {
  JsonDocument doc;
  toJson(doc);
  std::string blob;
  serializeJson(doc, blob);  // ArduinoJson 支持 std::string 输出(项目已开启 ARDUINOJSON_ENABLE_STD_STRING)

  Preferences prefs;
  prefs.begin(kNvsNamespace, /*readOnly=*/false);
  const bool ok = prefs.putString(kNvsKey, blob.c_str());
  prefs.end();

  if (!ok) LOG_ERR("WCS", "NVS putString failed (blob size=%u)", (unsigned)blob.size());
  return ok;
}

bool WifiCredentialStore::save() {
  std::lock_guard<std::mutex> lk(storeMutex);
  return save_locked();
}

// 【作用】持锁版迁移: 读 SD 旧 /.crosspoint/wifi.json(若存在) → 装进内存 → save_locked() 写 NVS。
//       仅首启且 NVS 为空时调用(load 持有锁后调用)。返回 true=确有旧文件并已迁移。
bool WifiCredentialStore::migrateFromSd_locked() {
  JsonDocument doc;
  if (!readDocFromFile("/.aireader/wifi.json", doc)) {
    return false;  // 文件不存在(从未存过) → 无需迁移
  }

  credentials.clear();
  lastConnectedSsid = doc["lastConnectedSsid"] | "";
  bool needsResave = false;
  JsonArrayConst arr = doc["credentials"].as<JsonArrayConst>();
  for (JsonObjectConst obj : arr) {
    if (credentials.size() >= MAX_NETWORKS) break;
    WifiCredential cred;
    cred.ssid = obj["ssid"] | "";
    cred.password = extractPassword(obj, needsResave);
    credentials.push_back(cred);
  }

  LOG_INF("WCS", "migrated %zu WiFi credential(s) from SD wifi.json to NVS", credentials.size());
  save_locked();  // 写进 NVS(密码按原格式重新混淆)
  return true;
}

bool WifiCredentialStore::addCredential(const std::string& ssid, const std::string& password) {
  const auto cred = find_if(credentials.begin(), credentials.end(),
                            [&ssid](const WifiCredential& cred) { return cred.ssid == ssid; });
  if (cred != credentials.end()) {
    cred->password = password;
    LOG_DBG("WCS", "Updated credentials for: %s", ssid.c_str());
    return save();
  }

  if (credentials.size() >= MAX_NETWORKS) {
    LOG_DBG("WCS", "Cannot add more networks, limit of %zu reached", MAX_NETWORKS);
    return false;
  }

  credentials.push_back({ssid, password});
  LOG_DBG("WCS", "Added credentials for: %s", ssid.c_str());
  return save();
}

bool WifiCredentialStore::recordConnectionSuccess(const std::string& ssid, const std::string& password) {
  if (ssid.empty()) {
    LOG_DBG("WCS", "recordConnectionSuccess: empty ssid, skip");
    return false;
  }

  const auto cred = std::find_if(credentials.begin(), credentials.end(),
                                 [&ssid](const WifiCredential& c) { return c.ssid == ssid; });
  bool changed = false;

  if (cred != credentials.end()) {
    // ssid 已存在: 仅当密码不一致才更新(一致则不触发 NVS 写, 避免无意义的闪存磨损)
    if (cred->password != password) {
      cred->password = password;
      changed = true;
      LOG_DBG("WCS", "recordConnectionSuccess: password changed for %s, update", ssid.c_str());
    }
  } else {
    // ssid 不存在: 走与 addCredential 一致的"满 8 条拒绝"语义, 不静默丢弃旧网络
    if (credentials.size() >= MAX_NETWORKS) {
      LOG_DBG("WCS", "recordConnectionSuccess: %zu networks cap reached, cannot add %s", MAX_NETWORKS, ssid.c_str());
    } else {
      credentials.push_back({ssid, password});
      changed = true;
      LOG_DBG("WCS", "recordConnectionSuccess: added %s", ssid.c_str());
    }
  }

  // lastConnectedSsid 变化也需落盘(下次自动重连 / 连接优先使用此 cred)
  if (lastConnectedSsid != ssid) {
    lastConnectedSsid = ssid;
    changed = true;
  }

  if (changed) {
    return save();  // save() 内部持 storeMutex 写 NVS, 本函数不另持锁(防递归死锁)
  }
  LOG_DBG("WCS", "recordConnectionSuccess: no change for %s, skip NVS write", ssid.c_str());
  return true;
}

bool WifiCredentialStore::removeCredential(const std::string& ssid) {
  const auto cred = find_if(credentials.begin(), credentials.end(),
                            [&ssid](const WifiCredential& cred) { return cred.ssid == ssid; });
  if (cred != credentials.end()) {
    credentials.erase(cred);
    LOG_DBG("WCS", "Removed credentials for: %s", ssid.c_str());
    if (ssid == lastConnectedSsid) {
      clearLastConnectedSsid();
    }
    return save();
  }
  return false;  // Not found
}

const WifiCredential* WifiCredentialStore::findCredential(const std::string& ssid) const {
  const auto cred = find_if(credentials.begin(), credentials.end(),
                            [&ssid](const WifiCredential& cred) { return cred.ssid == ssid; });

  if (cred != credentials.end()) {
    return &*cred;
  }

  return nullptr;
}

bool WifiCredentialStore::hasSavedCredential(const std::string& ssid) const { return findCredential(ssid) != nullptr; }

void WifiCredentialStore::setLastConnectedSsid(const std::string& ssid) {
  if (lastConnectedSsid != ssid) {
    lastConnectedSsid = ssid;
    save();
  }
}

const std::string& WifiCredentialStore::getLastConnectedSsid() const { return lastConnectedSsid; }

void WifiCredentialStore::clearLastConnectedSsid() {
  if (!lastConnectedSsid.empty()) {
    lastConnectedSsid.clear();
    save();
  }
}

void WifiCredentialStore::clearAll() {
  credentials.clear();
  lastConnectedSsid.clear();
  save();
  LOG_DBG("WCS", "Cleared all WiFi credentials");
}
