// ===========================================================================
// SdFileBleActivity.cpp — "SD Bluetooth" 蓝牙文件浏览传输页实现
// ---------------------------------------------------------------------------
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <ArduinoJson.h>          → deserializeJson / serializeJson / JsonDocument / JsonArray / JsonObject：
//                               解析手机下发的 JSON 报文, 以及把目录列表拼成 JSON 报文。
//   <GfxRenderer.h>          → GfxRenderer 渲染器: clearScreen / drawText / getLineHeight /
//                                getScreenWidth / getScreenHeight / displayBuffer / Rect / Color。
//   <HalStorage.h>           → Storage 宏(HalStorage::getInstance()) + HalFile: open / isDirectory /
//                                getName / fileSize64 / rewindDirectory / openNextFile / close / operator bool。
//   <I18n.h>                 → tr() 宏 + I18N 单例, 取 STR_BACK / STR_SELECT 等字串。
//   <Logging.h>              → LOG_INF / LOG_ERR / LOG_DBG(printf 风格日志宏, 需 const char*)。
//   <MappedInputManager.h>   → wasReleased(Button::Confirm/Back); mapLabels(...) 重排 4 机位按键标签。
//   <NimBLEAdvertising.h>    → NimBLEAdvertising: getAdvertising / addServiceUUID / enableScanResponse /
//                                setName / startAdvertising。
//   <NimBLECharacteristic.h> → NimBLECharacteristic / NIMBLE_PROPERTY(READ/WRITE/NOTIFY) / getValue。
//   <NimBLEDevice.h>         → NimBLEDevice: init / isInitialized / createServer / getAdvertising /
//                                startAdvertising / stopAdvertising / deinit。
//   <NimBLEServer.h>         → NimBLEServer: createService / getPeerDevices / disconnect。
//   <NimBLEService.h>        → NimBLEService: createCharacteristic / start。
//   <algorithm> / <atomic> / <mutex> / <string>
//     → std::atomic(跨任务标志) / std::mutex(UI 字符串跨任务读写锁) / std::string。
//   "components/UITheme.h"   → UITheme::getInstance(): getMetrics() 拿 ThemeMetrics; GUI 暴露 drawHeader /
//                                drawButtonHints。
//   "fontIds.h"              → UI_12_FONT_ID / UI_12_FONT_ID 字体常量。
//   "util/DeviceUtils.h"     → DeviceUtils::getSerialNumber() 取设备序列号(作 BLE 广播名)。
// ===========================================================================

#include "SdFileBleActivity.h"

#include <ArduinoJson.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <MappedInputManager.h>
#include <NimBLEAdvertising.h>
#include <NimBLECharacteristic.h>
#include <NimBLEDevice.h>
#include <NimBLEServer.h>
#include <NimBLEService.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>

#include "components/UITheme.h"
#include "fontIds.h"
#include "I18nKeys.h"
#include "util/DeviceUtils.h"

const char* const TAG = "SdFileBle";
// 复用 VRCodeActivity 的 GATT 服务/特征 UUID: 手机 App 已按 FE10/FE11 过滤, 两个 Activity 切换时
// BLE 已被对方完整 deinit, 本页从零建栈, 不会与历史服务冲突。
constexpr char SERVICE_UUID[] = "0000FE10-0000-1000-8000-00805F9B34FB";
constexpr char CHARACTERISTIC_UUID[] = "0000FE11-0000-1000-8000-00805F9B34FB";

// 前向声明: 下方全局指针 cb 在类定义前需用到类型名; 先声明类名(指针可用不完整类型), 类完整定义在其后。
class SdCharCallbacks;
static NimBLEServer* srv = nullptr;          // GATT server(从零建栈, 退出即置空)
static NimBLEService* svc = nullptr;         // 配对服务
static NimBLECharacteristic* chr = nullptr;  // 读写+notify 特征(手机经此下发指令/收列表)
static SdCharCallbacks* cb = nullptr;        // 本项目 new 的回调对象, 退出时手动 delete

static bool s_phoneSubscribed = false;       // 手机是否已订阅本特征通知(CCCD 打开)
static bool s_btEverConnected = false;       // 本页生命周期内是否曾与手机建立连接
static std::atomic<bool> s_pendingOpen{false};  // 手机请求"打开目录"待消费标志(由 loop 主任务消费)
static std::string s_openPath;               // 待打开路径(与 s_pendingOpen 配对, 经 s_pathMtx 保护)
static std::mutex s_pathMtx;                 // 保护 s_openPath 跨任务读写(onWrite 写 / loop 读)
static std::atomic<bool> s_exitRequested{false};  // 手机显式结束本页请求(loop 消费后 finish)
static bool s_lockConfirmRelease = false;         // 进入时若 Confirm 正被按住(来自上一页选中键), 吞掉其抬起避免误退

// UI 状态字符串: loop 主任务写, render 渲染任务读, 经 s_uiMtx 互斥避免撕裂读。
static std::mutex s_uiMtx;
static std::string s_status;       // 屏幕状态行(如 "Waiting for phone..." / "Phone connected" / "Sent /books (N)")
static std::string s_openedPath;   // 最近一次已枚举的路径(供 render 显示)

// 作用: 原子地更新屏幕状态(主任务写)。
// 【入参】status — 新状态行; openedPath — 非空时同时更新"最近打开路径"。
static void setUiStatus(const std::string& status, const std::string& openedPath = "") {
  std::lock_guard<std::mutex> lk(s_uiMtx);
  s_status = status;
  if (!openedPath.empty()) s_openedPath = openedPath;
}

// ── 设备 → 手机的发送辅助函数(文件作用域, 静态 chr 可见) ──────────────────────
// 作用: 通过 BLE 通知(notify)把字符串发给手机。
//       返回 bool: true=已成功下发(手机已订阅通知), false=无订阅者/未连接(NimBLE 不会真发, 安全)。
//       注意: BLE notify 受 MTU 限制, 超长数据按 200 字节切片、顺序 notify; 手机端需在本轮请求内
//             累积各分片、拼接成完整报文后再解析。
bool sendToPhone(const std::string& msg) {
  if (!chr || !NimBLEDevice::isInitialized()) return false;
  constexpr size_t kChunkSize = 200;
  if (msg.size() <= kChunkSize) {
    bool ok = chr->notify(msg);  // 返回值: true=已发(手机已订阅), false=无订阅者/未连接
    LOG_INF(TAG, "sendToPhone: -> %s", msg.c_str());
    LOG_DBG(TAG, "sendToPhone: notified %uB -> %s", (unsigned)msg.size(), ok ? "OK" : "FAIL");
    return ok;
  }
  const size_t total = (msg.size() + kChunkSize - 1) / kChunkSize;  // 向上取整, 总片数
  bool allOk = true;
  for (size_t i = 0; i < total; ++i) {
    const size_t off = i * kChunkSize;
    const size_t len = std::min(kChunkSize, msg.size() - off);  // 末片可能不足 200B
    const std::string chunk = msg.substr(off, len);             // 纯二进制切片, 不附加分片头
    const bool ok = chr->notify(chunk);
    allOk = allOk && ok;
    // LOG_INF(TAG, "sendToPhone[chunk %u/%u]: -> %s", (unsigned)(i + 1), (unsigned)total, chunk.c_str());
    LOG_DBG(TAG, "sendToPhone: notified %uB -> %s", (unsigned)len, ok ? "OK" : "FAIL");
    if (i + 1 < total) delay(10);  // 片间短延时, 避免 NimBLE 通知队列溢出丢片
  }
  return allOk;
}

// 作用: 在报文里定位 key, 取其后 ':' 到 ',' / '}' / ']' 之间的片段作为值, 去首尾空白与引号。
//       用于兼容不严格引号的松散写法; 标准 JSON 优先交给 ArduinoJson。
// 【入参】s — 原始报文; key — 字段名(如 "cmd")。
// 【返回值】std::string — 提取值(已去引号/空白); 找不到返回空串。
static std::string extractField(const std::string& s, const char* key) {
  const std::string needle(key);
  for (size_t pos = s.find(needle); pos != std::string::npos; pos = s.find(needle, pos + 1)) {
    if (pos > 0 &&
        !(s[pos - 1] == '{' || s[pos - 1] == ',' || s[pos - 1] == ' ' || s[pos - 1] == '\t' || s[pos - 1] == '['))
      continue;
    size_t k = pos + needle.size();
    while (k < s.size() && (s[k] == ' ' || s[k] == '\t')) ++k;
    if (k >= s.size() || s[k] != ':') continue;
    k++;
    while (k < s.size() && (s[k] == ' ' || s[k] == '\t')) ++k;
    size_t end = k;
    while (end < s.size() && s[end] != ',' && s[end] != '}' && s[end] != ']') ++end;
    std::string val = s.substr(k, end - k);
    size_t a = 0, b = val.size();
    while (a < b && (val[a] == ' ' || val[a] == '\t' || val[a] == '"' || val[a] == '\'')) ++a;
    while (b > a && (val[b - 1] == ' ' || val[b - 1] == '\t' || val[b - 1] == '"' || val[b - 1] == '\'')) --b;
    return val.substr(a, b - a);
  }
  return "";
}

// 作用: 解析手机下发报文, 提取 cmd / op / open 指令的 path。
// 【入参】data — WRITE 原始字符串。
// 【出参】cmd — 顶层命令("sd"/"sdexit"); op — sd 指令的子操作("hello"/"open"); openPath — open 指令的 path(可空)。
// 【返回值】bool — true=解析到非空 cmd。先走 ArduinoJson, 失败回退 extractField 兼容松散写法。
static bool parseSdMessage(const std::string& data, std::string& cmd, std::string& op, std::string& openPath) {
  cmd.clear();
  op.clear();
  openPath.clear();
  JsonDocument doc;
  if (!deserializeJson(doc, data)) {
    const char* c = doc["cmd"] | "";
    cmd = c;
    const char* o = doc["op"] | "";
    op = o;
    const char* p = doc["path"] | "";
    openPath = p;
    return !cmd.empty();
  }
  cmd = extractField(data, "cmd");
  op = extractField(data, "op");
  openPath = extractField(data, "path");
  return !cmd.empty();
}

// 作用: 枚举 path 目录, 拼 JSON, 切片 notify 给手机。
//       在主任务(loop)上下文调用, 不在 NimBLE 回调任务内直接碰 FATFS, 保证 SD 访问线程安全。
// 【入参】path — 待打开的目录路径(形如 "/books" 或 "/"); 必须位于 SD 根 "/" 之下, 含 ".." 视为非法。
// 【返回值】无。成功 -> notify {"cmd":"sd","op":"list",...}; 失败 -> notify {"cmd":"sd","op":"error",...}。
static void enumerateAndSend(const std::string& path) {
  // 路径安全校验: 必须在 SD 根 "/" 之下, 拒绝 ".." 越权访问。
  if (path.empty() || path[0] != '/' || path.find("..") != std::string::npos) {
    sendToPhone("{\"cmd\":\"sd\",\"op\":\"error\",\"msg\":\"invalid path\"}");
    setUiStatus(tr(STR_SD_BT_PATH_INVALID));
    LOG_ERR(TAG, "open rejected(invalid): %s", path.c_str());
    return;
  }
  // 作用: Storage.open(path) -> HalFile, 打开目录用于枚举; 失败/非目录都回 error。
  HalFile dir = Storage.open(path.c_str());
  if (!dir || !dir.isDirectory()) {
    sendToPhone("{\"cmd\":\"sd\",\"op\":\"error\",\"msg\":\"path not found\"}");
    setUiStatus(tr(STR_SD_BT_PATH_NOT_FOUND));
    LOG_ERR(TAG, "open failed(not dir): %s", path.c_str());
    return;
  }
  // 作用: rewindDirectory() 把目录读指针归零, 之后 openNextFile() 逐个取出子项(文件/子目录)。
  dir.rewindDirectory();

  // 用 ArduinoJson 拼响应(条目多时体积大, sendToPhone 内部按 200B 切片下发)。
  JsonDocument doc;
  doc["cmd"] = "sd";
  doc["op"] = "list";
  doc["path"] = path;
  JsonArray entries = doc.createNestedArray("entries");  // 作用: createNestedArray 建 "entries" 数组, 返回 JsonArray 句柄

  size_t count = 0;
  constexpr size_t kMaxEntries = 400;  // 上限保护: 防止巨型目录撑爆 JSON buffer
  for (HalFile f = dir.openNextFile(); f; f = dir.openNextFile()) {
    if (count >= kMaxEntries) break;
    char nameBuf[256];
    // 作用: getName(buf, len) 取出本子项名称(不含路径), 写入 nameBuf; 返回写入长度。
    f.getName(nameBuf, sizeof(nameBuf));
    const bool isDir = f.isDirectory();  // 作用: isDirectory() 判断本项是目录还是文件
    JsonObject o = entries.createNestedObject();  // 作用: 在数组里追加一个空对象并返回句柄
    if (isDir) {
      // 目录: 名称尾部追加 '/', 与 FileBrowserActivity 约定一致; 大小恒 0。
      std::string dn = nameBuf;
      dn += "/";
      o["n"] = dn;  // n = 名称
      o["d"] = 1;   // d = 是否目录(1)
      o["s"] = 0;   // s = 大小(目录恒 0)
    } else {
      o["n"] = nameBuf;
      o["d"] = 0;
      // 作用: fileSize64() 返回文件字节数(uint64_t); JSON 直接序列化整数。
      o["s"] = f.fileSize64();
    }
    ++count;
  }
  dir.close();

  std::string out;
  // 作用: serializeJson(doc, out) 把 JSON 树压成字符串写入 out(std::string 重载)。
  serializeJson(doc, out);
  const bool ok = sendToPhone(out);
  // 更新屏幕状态(主任务上下文, render 读取显示)。
  char buf[64];
  snprintf(buf, sizeof(buf), tr(STR_SD_BT_SENT_ITEMS), path.c_str(), (unsigned)count);
  setUiStatus(buf, path);
  LOG_INF(TAG, "enumerate %s -> %u entries, notify %s", path.c_str(), (unsigned)count, ok ? "OK" : "FAIL");
}

// 命名子类: 标准 C++, 可读、可复用、好调试
class SdCharCallbacks : public NimBLECharacteristicCallbacks {
 public:
  // 作用: 手机订阅/取消订阅本特征通知(CCCD)时由协议栈回调。
  //       记录 s_phoneSubscribed, 供 sendToPhone 判断是否真有手机在听(未订阅时 notify 无效)。
  void onSubscribe(NimBLECharacteristic* pCharacteristic, NimBLEConnInfo& connInfo, uint16_t subValue) override {
    s_phoneSubscribed = (subValue != 0);  // 0=取消订阅, 非0=已订阅
    if (subValue != 0) s_btEverConnected = true;
    LOG_DBG(TAG, "onSubscribe subValue=%u", subValue);
  }

  // 作用: 手机 WRITE 本特征时回调(NimBLE host 任务上下文)。
  //       在此只做"解析 + 置标志", 绝不阻塞、绝不在此直接枚举 FATFS(线程安全):
  //       真正的目录枚举放到主任务 loop()(由 s_pendingOpen 标志驱动)完成。
  void onWrite(NimBLECharacteristic* pCharacteristic, NimBLEConnInfo& connInfo) override {
    std::string data = pCharacteristic->getValue<std::string>();  // 作用: getValue<std::string>() 取 WRITE 报文
    LOG_DBG(TAG, "onWrite data:%s", data.c_str());

    std::string cmd, op, openPath;
    if (!parseSdMessage(data, cmd, op, openPath)) {
      LOG_DBG(TAG, "onWrite: ignored (empty cmd)");
      return;
    }
    if (cmd == "sdexit") {
      // 手机显式结束本页: 仅置标志, 由主循环 loop()(主任务上下文)调 finish(), 不在回调里操作 activity 栈。
      s_exitRequested.store(true, std::memory_order_release);
      LOG_INF(TAG, "onWrite: recv sdexit -> request finish");
      return;
    }
    if (cmd != "sd") {
      LOG_DBG(TAG, "onWrite: unknown cmd=%s", cmd.c_str());
      return;
    }
    if (op == "hello") {
      // 握手: 直接回 ack(无需碰 SD)。
      sendToPhone("{\"cmd\":\"sd\",\"op\":\"hello\",\"result\":\"ok\"}");
      return;
    }
    if (op == "open") {
      // 把"打开目录"请求交给主任务 loop() 消费, 避免在 NimBLE 回调任务内直接枚举 FATFS。
      std::lock_guard<std::mutex> lk(s_pathMtx);
      s_openPath = openPath.empty() ? std::string("/") : openPath;  // 无 path 默认根目录
      s_pendingOpen.store(true, std::memory_order_release);
      LOG_INF(TAG, "onWrite: queued open path=%s", s_openPath.c_str());
      return;
    }
    LOG_DBG(TAG, "onWrite: unknown op=%s", op.c_str());
  }

  void onRead(NimBLECharacteristic* pCharacteristic, NimBLEConnInfo& connInfo) override {
    // 可选: 手机 READ 时回当前值(本页不依赖 READ, 留空)。
  }
};

// 作用: 拉起 BLE GATT server(peripheral 角色), 广播配对服务。
//       退出路径: onExit 调 stopBluetoothFull()(完整 deinit), srv/svc/chr/cb 全部置空,
//       故"退出本页 -> 再进入"是从零重建; 此处 srv==nullptr 守卫避免重复注册进 GATT 数据库。
//       另含兜底: 若 NimBLE 已初始化但本文件 srv 为 null(理论不会发生, VRCode 已完整 deinit),
//       先彻底拆残留栈再重建, 杜绝重复服务。
static void startBleStack() {
  const std::string& btName = DeviceUtils::getSerialNumber();
  LOG_DBG(TAG, "startBleStack btName:%s", btName.c_str());
  // 兜底: 残留栈检测。
  if (NimBLEDevice::isInitialized() && srv == nullptr) {
    LOG_INF(TAG, "BLE already up with foreign server, tearing down first");
    NimBLEDevice::stopAdvertising();
    NimBLEDevice::deinit(true);  // 释放 BT 控制器内存
    srv = nullptr;
    svc = nullptr;
    chr = nullptr;
    delete cb;
    cb = nullptr;
  }
  if (!NimBLEDevice::isInitialized()) {
    if (!NimBLEDevice::init(btName.c_str())) {  // 作用: NimBLEDevice::init(name) 初始化协议栈(幂等)
      LOG_ERR(TAG, "NimBLE init failed");
      return;
    }
  }
  if (srv == nullptr) {
    srv = NimBLEDevice::createServer();  // 作用: createServer() 建 GATT server(已存在则返已有对象)
    svc = srv->createService(SERVICE_UUID);  // 作用: createService(uuid) 建配对服务
    chr = svc->createCharacteristic(CHARACTERISTIC_UUID,
                                    NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::NOTIFY);
    svc->start();  // 作用: svc->start() 把服务注册进 GATT 数据库(仅建好后调用一次)
  }
  cb = new SdCharCallbacks();  // 每次进入新建回调对象(退出时已 delete)
  chr->setCallbacks(cb);       // 作用: setCallbacks 把回调挂到特征上, 接收 WRITE/订阅事件
  // 配置广播包: 128 位 UUID 进广播包(flag+UUID<31B), 名字走 scan response, 避免广播包 31B 上限被丢弃。
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->addServiceUUID(SERVICE_UUID);  // 128 位 UUID 进广播包, 供 App 按 FE10 过滤
  adv->enableScanResponse(true);      // 开启 scan response, 名字走响应包
  adv->setName(btName.c_str());       // "AI-Reader" 进 scan response, 手机主动扫描后可见
  bool advOk = NimBLEDevice::startAdvertising();  // 作用: 启动可发现广播; 返回值 true=成功
  LOG_INF(TAG, "bt startAdvertising -> %s", advOk ? "OK" : "FAILED");
}

void SdFileBleActivity::startBluetooth() {
  // 作用: 进入本页时的 BLE 拉起入口(成员函数)。实际建栈逻辑在 startBleStack()(static)。
  startBleStack();
}

// 作用: 完整拆除 BLE 栈(含 BT 控制器), 释放其占用的内部 SRAM。
//       安全顺序: 先停广播 -> 断开所有已连手机 -> deinit(true) 释放内存; 若直接 deinit(true) 而手机仍连着,
//       会在删除内部 client 的 ~NimBLEClient 时踩到不一致状态 -> InstrFetchProhibited。
// 【返回值】无。执行后 srv/svc/chr/cb 全部置空, NimBLE 不再初始化。
static void stopBluetoothFullImpl() {
  if (!NimBLEDevice::isInitialized()) {
    srv = nullptr;
    svc = nullptr;
    chr = nullptr;
    cb = nullptr;
    return;
  }
  NimBLEDevice::stopAdvertising();  // 作用: 停广播, 不再接受新连接
  if (srv) {
    for (uint16_t h : srv->getPeerDevices()) {  // 作用: getPeerDevices() 取所有已连手机句柄
      srv->disconnect(h);  // 作用: disconnect(handle) 断开指定手机, 避免 deinit 时删活跃 client 崩溃
    }
  }
  NimBLEDevice::deinit(true);  // 作用: deinit(true) 删 server/service/characteristic/client 并释放 BT 控制器内存
  srv = nullptr;
  svc = nullptr;
  chr = nullptr;
  delete cb;  // cb 是本项目 new 的, NimBLE 不负责释放, 必须手动删(delete nullptr 安全)
  cb = nullptr;
}

void SdFileBleActivity::stopBluetoothFull() {
  // 作用: 成员入口, 转调静态 stopBluetoothFullImpl()(同 VRCodeActivity 的 stopBluetoothFull 语义)。
  stopBluetoothFullImpl();
}

bool SdFileBleActivity::teardownBleForWifi() {
  // 外部统一入口(语义见头文件注释)。只在本页确实持有活跃 server 时才真正拆栈, 避免
  // "本页先 deinit, 而栈由 VRCodeActivity 持有且手机仍连着"时 ~NimBLEClient 删活跃 client 崩溃。
  if (srv == nullptr) {
    // 本页未持有 server: 只归零自身句柄, 绝不碰栈。
    srv = nullptr;
    svc = nullptr;
    chr = nullptr;
    delete cb;  // delete nullptr 安全
    cb = nullptr;
    return false;
  }
  LOG_INF(TAG, "[MEM] free heap before BLE teardown: %d bytes", ESP.getFreeHeap());
  stopBluetoothFullImpl();  // 停广播 -> 断所有 peer -> deinit(true) -> 句柄归零
  LOG_INF(TAG, "[MEM] free heap after BLE teardown: %d bytes", ESP.getFreeHeap());
  return true;
}

void SdFileBleActivity::onEnter() {
  Activity::onEnter();
  s_phoneSubscribed = false;
  s_btEverConnected = false;
  s_pendingOpen.store(false, std::memory_order_release);
  s_exitRequested.store(false, std::memory_order_release);
  setUiStatus(tr(STR_WAITING_FOR_PHONE));
  s_openedPath.clear();
  // 进入时若 Confirm 正被按住(本页由 SyncApp 菜单 Confirm 启动), 记一笔: 其抬起边沿只在当前帧/后续帧消费,
  // 需在 loop 里吞掉一次, 避免"上一页的选中键抬起"被误判为本页的退出键(串页误退)。
  s_lockConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);
  startBluetooth();  // 本页无前置扫描, 进入即拉起 BLE 广播
  requestUpdate();
}

void SdFileBleActivity::onExit() {
  // 作用: 离开本页时完整拆除 BLE(停广播 -> 断手机 -> deinit 释放内存), 使 free 堆回到高位。
  stopBluetoothFull();
  Activity::onExit();
}

void SdFileBleActivity::loop() {
  // 连接状态变化 -> 触发重绘(订阅/退订或 BLE 初始化变化)。
  static bool s_lastSub = false;
  static bool s_lastInit = false;
  const bool subNow = s_phoneSubscribed;
  const bool initNow = NimBLEDevice::isInitialized();
  if (subNow != s_lastSub || initNow != s_lastInit) {
    s_lastSub = subNow;
    s_lastInit = initNow;
    setUiStatus(subNow ? tr(STR_PHONE_CONNECTED) : tr(STR_WAITING_FOR_PHONE));
    requestUpdate();
  }
  // 消费"打开目录"请求(主任务上下文, 安全枚举 SD)。
  if (s_pendingOpen.exchange(false, std::memory_order_acq_rel)) {
    std::string p;
    {
      std::lock_guard<std::mutex> lk(s_pathMtx);
      p = s_openPath;  // 取出待打开路径(拷贝后解锁, 枚举期间不持锁)
    }
    enumerateAndSend(p);
    requestUpdate();  // 枚举完成, 刷新屏幕状态行/路径
  }
  // 手机显式结束本页: 主循环(主任务)检测后置标志并 finish()(跨任务安全)。
  if (s_exitRequested.load(std::memory_order_acquire)) {
    s_exitRequested.store(false, std::memory_order_release);
    finish();
    return;
  }
  // 返回/确认键 -> 离开本页(经 startActivityForResult 进入则回 SyncApp, 否则回首页)。
  // 若进入时 Confirm 正被按住(来自上一页的选中键), 先吞掉其抬起边沿, 不在本页误退。
  if (s_lockConfirmRelease) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      s_lockConfirmRelease = false;  // 仅消费本次抬起, 不退出
    }
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
      (mappedInput.wasReleased(MappedInputManager::Button::Confirm) && !s_lockConfirmRelease)) {
    finish();
    return;
  }
}

// 【入参】RenderLock&& —— 渲染任务持有的互斥锁, 全程持有到函数返回。
// 【返回值】无。末尾必须调 displayBuffer(), 否则只改了内存缓冲, 墨水屏不会刷新。
void SdFileBleActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto& theme = UITheme::getInstance();
  const auto metrics = theme.getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const int sidePad = metrics.contentSidePadding;

  // 顶部标题栏(与 SyncApp / VRCode 同构)
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_SD_BLUETOOTH));

  // 取 UI 状态快照(经 s_uiMtx 保护, 避免与 loop 主任务并发读写撕裂)。
  std::string st, op;
  {
    std::lock_guard<std::mutex> lk(s_uiMtx);
    st = s_status;
    op = s_openedPath;
  }

  int y = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing * 2;
  // 状态行
  renderer.drawText(UI_12_FONT_ID, sidePad, y, st.c_str());
  y += renderer.getLineHeight(UI_12_FONT_ID) + metrics.verticalSpacing;

  // 最近一次打开的路径
  if (!op.empty()) {
    const std::string pathLine = std::string(tr(STR_SD_BT_PATH_PREFIX)) + op;
    renderer.drawText(UI_12_FONT_ID, sidePad, y, pathLine.c_str());
    y += renderer.getLineHeight(UI_12_FONT_ID) + metrics.verticalSpacing;
  }

  // 底部提示: 告诉用户在手机端发什么指令
  const int hintY = pageHeight - metrics.buttonHintsHeight - metrics.verticalSpacing;
  renderer.drawText(UI_12_FONT_ID, sidePad, hintY, tr(STR_OPEN_APP));

  // 底部按键提示
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}
