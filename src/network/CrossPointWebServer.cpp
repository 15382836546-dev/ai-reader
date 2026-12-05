#include "CrossPointWebServer.h"

#include <ArduinoJson.h>
#include <FsHelpers.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <Logging.h>
#include <SDCardManager.h>  // SdMan.sdTotalBytes()/sdUsedBytes() —— /api/status 增加 SD 卡空间字段(sdTotalMB/sdFreeMB)
#include <WiFi.h>
#include <esp_efuse.h>
#include <esp_efuse_table.h>
#include <lwip/sockets.h>   // SOL_SOCKET / SO_SNDTIMEO —— 给 HTTP 连接设发送超时, 防弱网卡死 loopTask
#include <errno.h>          // errno —— armSendTimeout() 失败时打印具体错误码
#include <esp_heap_caps.h>  // heap_caps_get_largest_free_block(MALLOC_CAP_8BIT): 诊断 _prevFb 释放后的最大连续 DRAM 块

#include <algorithm>
#include <cctype>
#include <cstring>  // strcmp —— 递归删除目录树时跳过 "." / ".." 这两个非真实条目
#include <utility>  // std::pair / std::move —— 递归删除用的显式栈帧
#include <vector>   // std::vector —— 递归删除用的显式栈(代替函数递归, 避免深目录爆栈)

#include "CrossPointSettings.h"
#include "activities/ActivityManager.h"
#include "FontInstaller.h"
#include "network/BleTeardown.h"  // teardownBleForWifi(): 启动前拆 BLE, 回收 BT 控制器 ~45KB
#include "OpdsServerStore.h"
#include "SdCardFontSystem.h"
#include "SettingsList.h"
#include "SilentRestart.h"  // silentRestartToPhoneTransfer(): 堆闸门低堆时的静默重启(重启后直达传书页)
#include "WebDAVHandler.h"
#include "WifiCredentialStore.h"
#include "html/FilesPageHtml.generated.h"
#include "html/FontsPageHtml.generated.h"
#include "html/HomePageHtml.generated.h"
#include "html/SettingsPageHtml.generated.h"
#include "html/FilesCss.generated.h"
#include "html/FilesAppJs.generated.h"
#include "html/js/jszip_minJs.generated.h"
#include "util/BookCacheUtils.h"
#include "util/TaskWatchdog.h"
#include "util/DeviceUtils.h"
namespace {
// Folders/files to hide from the web interface file browser
// Note: Items starting with "." are automatically hidden
constexpr const char* HIDDEN_ITEMS[] = {"System Volume Information", "XTCache"};
constexpr uint16_t UDP_PORTS[] = {54982, 48123, 39001, 44044, 59678};
constexpr uint16_t LOCAL_UDP_PORT = 8134;

// 发送超时常量(毫秒): 弱网/客户端不 ACK 时, 阻塞 socket 写最多等这么久就放弃,
// 防止单次 handleClient() 卡死 loopTask 触发 TWDT(默认 5s) 重启。
constexpr int kSendTimeoutMs = 2000;

// 作用: 给当前 HTTP 连接的 socket 设置发送超时(SO_SNDTIMEO)。
//       ESP32 默认 SO_SNDTIMEO=0(无限等待); 弱网下 client.write/send_P 会一直阻塞到
//       TCP 重传超时(数十秒), 直接饿死看门狗。设 2s 后阻塞写最多 2s 即返回(短写/错误),
//       loopTask 立即释放。正常网络下发送在毫秒级完成, 完全无感。
// 【入参】server 当前 WebServer 指针(其 client() 即本次请求连接, 与后续 send_P/sendContent 同一 fd)。
// 【实测结论·2026-08-31】本工程所链接的 lwIP **不启用** SO_SNDTIMEO：
//   调用返回 -1 / errno=22(EINVAL)，即 lwip_setsockopt 在 LWIP_SO_SNDTIMEO=0 时直接 return EINVAL。
//   因此本函数【从未真正生效过】，它唯一的实际作用是暴露了"发送超时保护缺失"这一事实。
//   现保留为"尽力而为"：成功则获得超时兜底；失败则置 s_disabled 不再重试，避免每请求刷一条 [E] 日志，
//   真正的保命手段改由 sendProgmemChunks() 的【分块发送 + 块间喂看门狗】承担。
static void armSendTimeout(WebServer* server) {
  static bool s_disabled = false;  // 该 lwIP 构建不支持 -> 只失败一次, 之后静默跳过
  if (!server || s_disabled) return;
  NetworkClient client = server->client();
  int to = kSendTimeoutMs;  // lwIP SO_SNDTIMEO 以毫秒为单位(u32_t)
  if (client.setSocketOption(SOL_SOCKET, SO_SNDTIMEO, &to, sizeof(to)) < 0) {
    s_disabled = true;
    LOG_ERR("WEB", "SO_SNDTIMEO unsupported (errno=%d); relying on chunked send + watchdog feed", errno);
  }
}

// 【作用】RAII 守卫：构造时让**当前任务**退出 TWDT 监控，析构时自动恢复订阅。
// 【为什么需要它·关键】"循环间隙喂狗"只能解决"多次短阻塞累积"的场景；但 lwIP 的
//   lwip_send 在 DRAM 枯竭时会【在一次调用内部】阻塞数秒（等 pbuf 分配 / 等 TCP 发送窗口），
//   而 send() 不返回，夹在块与块之间的 resetTaskWatchdogIfSubscribed() 就【永远执行不到】。
//   实测：/files(48KB) 分块+块间喂狗后仍卡 6s 触发 TWDT(ELF def1493fc)，即属此场景。
// 【取舍】守卫期间若真死锁，TWDT 检测不到；但 lwIP 有 TCP 重传超时兜底（数十秒~2min），
//   且对端是浏览器、连接终会完成或断开 —— 相比"每次打开 /files 必重启"明显更可接受。
// 【安全】esp_task_wdt_status(nullptr) 先探测是否已订阅；未订阅（如非 loopTask 调用）则全程空操作。
//        析构用 RAII，保证中途 return / 抛异常也能恢复订阅，不会永久丢失监控。
class TwdtSuspendGuard {
 public:
  // 【修复 2026-09-18】改用 Arduino 高层 disableLoopWDT()/enableLoopWDT() 替代裸 esp_task_wdt_delete/
  //   add(nullptr): 二者都会把 loopTask 移出 TWDT(长同步发送期间不被强杀), 但 disableLoopWDT 额外把
  //   核心内部 loopTaskWDTEnabled 置 false, 使 Arduino 在每轮 loop() 末尾的 esp_task_wdt_reset() 直接跳过 —
  //   不再刷 "task_wdt: ... task not found"(裸 delete 不修改该标志, 核心仍尝试喂狗并报错)。
  //   恢复用 enableLoopWDT() 重新订阅并置回 enabled=true, 沿用 CONFIG_ESP_TASK_WDT_TIMEOUT_S=5s, 无超时回归。
  TwdtSuspendGuard() : wasSubscribed_(esp_task_wdt_status(nullptr) == ESP_OK) {
    if (wasSubscribed_) disableLoopWDT();
  }
  ~TwdtSuspendGuard() {
    if (wasSubscribed_) enableLoopWDT();
  }
  TwdtSuspendGuard(const TwdtSuspendGuard&) = delete;
  TwdtSuspendGuard& operator=(const TwdtSuspendGuard&) = delete;

 private:
  bool wasSubscribed_;
};

// Static pointer for WebSocket callback (WebSocketsServer requires C-style callback)
CrossPointWebServer* wsInstance = nullptr;

// WebSocket upload state
HalFile wsUploadFile;
String wsUploadFileName;
String wsUploadPath;
size_t wsUploadSize = 0;
size_t wsUploadReceived = 0;
unsigned long wsUploadStartTime = 0;
bool wsUploadInProgress = false;
uint8_t wsUploadClientNum = 255;  // 255 = no active upload client
size_t wsLastProgressSent = 0;
String wsLastCompleteName;
size_t wsLastCompleteSize = 0;
unsigned long wsLastCompleteAt = 0;

String normalizeWebPath(const String& inputPath) {
  if (inputPath.isEmpty() || inputPath == "/") {
    return "/";
  }
  std::string normalized = FsHelpers::normalisePath(inputPath.c_str());
  String result = normalized.c_str();
  if (result.isEmpty()) {
    return "/";
  }
  if (!result.startsWith("/")) {
    result = "/" + result;
  }
  if (result.length() > 1 && result.endsWith("/")) {
    result = result.substring(0, result.length() - 1);
  }
  return result;
}

bool isProtectedItemName(const String& name) {
  if (name.startsWith(".")) {
    return true;
  }
  for (const auto* item : HIDDEN_ITEMS) {
    if (name.equals(item)) {
      return true;
    }
  }
  return false;
}
}  // namespace

// Global renderer instance defined in main.cpp; shared so the web server can grab the framebuffer.
extern GfxRenderer renderer;

// File listing page template - now using generated headers:
// - HomePageHtml (from html/HomePage.html)
// - FilesPageHeaderHtml (from html/FilesPageHeader.html)
// - FilesPageFooterHtml (from html/FilesPageFooter.html)
CrossPointWebServer::CrossPointWebServer() {}

CrossPointWebServer::~CrossPointWebServer() { stop(); }

void CrossPointWebServer::handleSnapshot() {
  const uint8_t* fb = renderer.getFrameBuffer();
  if (!fb) {
    server->send(500, "text/plain", "framebuffer unavailable");
    return;
  }
  std::vector<uint8_t> bmp;
  if (!ScreenshotUtil::encodeBmpToMemory(fb, renderer.getDisplayWidth(), renderer.getDisplayHeight(), bmp)) {
    server->send(500, "text/plain", "encode failed");
    return;
  }
  // image/bmp is rendered natively by browsers; refresh the URL to see the latest screen.
  // 【2026-08-31 修改·低内存安全】原实现 `String body(bmp.data(), bmp.size())` 会把整块 BMP
  //   再【完整拷贝一份】才发送 —— 在 DRAM 常只剩 ~15KB 的本设备上, 这是"分配失败 + 内存翻倍"的双重风险,
  //   且随后 send() 又是一次性阻塞发送(不喂狗) -> TWDT。现改为: 直接以 vector 底层缓冲分块发送,
  //   ① 省掉 String 拷贝那一整份内存; ② 块间喂看门狗, 与 sendProgmemChunks 同一保命策略。
  armSendTimeout(server.get());   // 尽力而为的超时兜底(该 lwIP 不支持时静默跳过)
  server->setContentLength(bmp.size());
  server->send(200, "image/bmp", "");  // content 为空 -> 只发响应头
  constexpr size_t kChunkSize = 1460;  // 一个 TCP MSS
  for (size_t off = 0; off < bmp.size(); off += kChunkSize) {
    const size_t n = (bmp.size() - off < kChunkSize) ? (bmp.size() - off) : kChunkSize;
    server->sendContent(reinterpret_cast<const char*>(bmp.data() + off), n);
    resetTaskWatchdogIfSubscribed();   // 块间喂狗
  }
  LOG_ERR("WEB", "handleSnapshot: served bmp (%u bytes, chunked)", static_cast<unsigned>(bmp.size()));
}

void CrossPointWebServer::handleApiCmd() {
  // 【作用】反向控制命令入口(Route A)。PC 端经 HTTP POST /api/cmd 下发控制指令,本处理器
  //        运行在设备主 loop 任务内(与 ActivityManager::loop() 同一任务,非渲染任务),
  //        因此可直接调用全局 activityManager 驱动设备重绘/切换活动/开书/休眠/重启,
  //        无需改动设备 UI 代码即可从电脑反控墨水屏。
  // 【入参】请求体二选一:
  //        - JSON:  POST /api/cmd  Content-Type: application/json  body={"cmd":"refresh"}
  //        - 表单:  POST /api/cmd?cmd=reader&arg=/books/x.txt  (或 curl -F cmd=reader -F arg=/books/x.txt)
  //        支持的 cmd: refresh / home / files / recents / settings / reader / sleep / reboot
  //        reader 必带 arg=书籍在 SD 卡上的绝对路径(须以 "/" 开头)。
  // 【返回值】HTTP 200 + JSON {"ok":true,"cmd":"...","result":"..."};参数或指令非法返回 400。
  String cmd;
  String arg;
  if (server->hasArg("plain")) {
    JsonDocument doc;
    const DeserializationError err = deserializeJson(doc, server->arg("plain"));
    if (err) {
      server->send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid JSON\"}");
      return;
    }
    cmd = doc["cmd"] | "";
    arg = doc["arg"] | "";
  } else {
    cmd = server->arg("cmd");
    arg = server->arg("arg");
  }
  cmd.trim();
  if (cmd.isEmpty()) {
    server->send(400, "application/json", "{\"ok\":false,\"error\":\"Missing cmd\"}");
    return;
  }

  JsonDocument resp;
  resp["ok"] = true;
  resp["cmd"] = cmd.c_str();

  if (cmd == "refresh") {
    // 重绘当前活动: requestUpdate(true) 直接 notify 渲染任务(与 renderTaskLoop 不同任务,安全)。
    activityManager.requestUpdate(true);
    resp["result"] = "redrawn";
  } else if (cmd == "home") {
    // 以下 goToX() 仅调用 replaceActivity() 置 pending,不立即消费:
    // 真正切换由外层 ActivityManager::loop() 在 WebServerActivity::loop() 返回后安全进行,
    // 避免在"仍在栈上的当前 Activity"内触发删除(use-after-free / delete-this)。
    activityManager.goHome();
    resp["result"] = "home";
  } else if (cmd == "files") {
    activityManager.goToFileBrowser();
    resp["result"] = "file_browser";
  } else if (cmd == "recents") {
    activityManager.goToRecentBooksPicker();  // [2026-10-23] 最近阅读唯一实现(黑底反白选择器)
    resp["result"] = "recent_books";
  } else if (cmd == "settings") {
    activityManager.requestGoToSettings();  // 延迟切换变体,不立即 loop()
    resp["result"] = "settings";
  } else if (cmd == "sleep") {
    activityManager.requestGoToSleep();  // 延迟切换变体,不立即 loop()
    resp["result"] = "sleep";
  } else if (cmd == "reader") {
    if (arg.isEmpty() || !arg.startsWith("/")) {
      server->send(400, "application/json",
                   "{\"ok\":false,\"error\":\"reader requires arg=absolute path starting with /\"}");
      return;
    }
    activityManager.goToReader(arg.c_str());
    resp["result"] = "reader";
    resp["path"] = arg.c_str();
  } else if (cmd == "reboot") {
    resp["result"] = "rebooting";
    String body;
    serializeJson(resp, body);
    server->send(200, "application/json", body);
    delay(100);  // 给 TCP 栈一点时间把响应 flush 出去再重启
    ESP.restart();
    return;  // ESP.restart() 不返回
  } else {
    server->send(400, "application/json", "{\"ok\":false,\"error\":\"Unknown cmd\"}");
    return;
  }

  String body;
  serializeJson(resp, body);
  server->send(200, "application/json", body);
}

void CrossPointWebServer::begin() {
  if (running) {
    LOG_DBG("WEB", "Web server already running");
    return;
  }

  // Check if we have a valid network connection (either STA connected or AP mode)
  const wifi_mode_t wifiMode = WiFi.getMode();
  const bool isStaConnected = (wifiMode & WIFI_MODE_STA) && (WiFi.status() == WL_CONNECTED);
  const bool isInApMode = (wifiMode & WIFI_MODE_AP) && (WiFi.softAPgetStationNum() >= 0);  // AP is running

  if (!isStaConnected && !isInApMode) {
    LOG_DBG("WEB", "Cannot start webserver - no valid network (mode=%d, status=%d)", wifiMode, WiFi.status());
    return;
  }

  // Store AP mode flag for later use (e.g., in handleStatus)
  apMode = isInApMode;

  // 【2026-08-31】分配 WebServer 之前先拆 BLE, 把 BT 控制器占用的 ~45KB 内部 SRAM 还给系统。
  //   原因: BLE 与 Wi-Fi 共存时 DRAM 实测只剩 free=9.4KB / largest=5.4KB, lwIP 发大页面
  //   (/files 达 48916B) 时 TCP 发送窗口(TCP_SND_BUF=5744B)填满后收不到浏览器 ACK,
  //   单次 lwip_send 阻塞 20s -> 响应被墙钟预算截断(更早的版本会直接 TWDT reboot)。
  //   拆除与句柄归零由各 BLE 页自己完成(见 BleTeardown.h 注释), 避免悬空指针。
  //   幂等: BLE 未起栈时为空操作, 可无条件调用。
  teardownBleForWifi("WEB");

  LOG_DBG("WEB", "[MEM] Free heap before begin: %d bytes", ESP.getFreeHeap());
  LOG_DBG("WEB", "Network mode: %s", apMode ? "AP" : "STA");

  LOG_DBG("WEB", "Creating web server on port %d...", port);
  server.reset(new WebServer(port));

  // Disable WiFi sleep to improve responsiveness and prevent 'unreachable' errors.
  // This is critical for reliable web server operation on ESP32.
  WiFi.setSleep(false);
  // Default varies by ESP32 core version. The activity's loss-recovery loop
  // relies on driver retries during transient disconnects.
  WiFi.setAutoReconnect(true);

  // Note: WebServer class doesn't have setNoDelay() in the standard ESP32 library.
  // We rely on disabling WiFi sleep for responsiveness.

  LOG_DBG("WEB", "[MEM] Free heap after WebServer allocation: %d bytes", ESP.getFreeHeap());

  if (!server) {
    LOG_ERR("WEB", "Failed to create WebServer!");
    return;
  }

  // Add Access-Control-Allow-* headers to every response so web-based clients
  // and PWAs on other origins can use the HTTP API. Preflight OPTIONS requests
  // are answered in handleNotFound().
  server->enableCORS(true);

  // Setup routes
  LOG_DBG("WEB", "Setting up routes...");
  server->on("/", HTTP_GET, [this] { handleRoot(); });
  server->on("/files", HTTP_GET, [this] { handleFileList(); });
  // 【2026-10-10】FileManager 资源拆分: 原本 53KB 的单页 /files 在低吞吐(<~0.3KB/s,
  // 源于 DRAM 碎片化导致 lwIP 拿不到干净 pbuf)下会超过 15s 单响应预算被截断 -> SPA 起不来。
  // 现把内联 CSS/JS 外置为独立 gzip 资源, 每个 <~6500B, 各自拥有独立 30s 预算;
  // HTML 壳仅 ~4.4KB, 永远先到达, 页面立即渲染骨架, 其余资源渐进加载。
  server->on("/css/files.css", HTTP_GET, [this] { handleFilesCss(); });
  server->on("/js/filesapp1.js", HTTP_GET, [this] { handleFilesAppJs(FilesAppJs1, FilesAppJs1CompressedSize); });
  server->on("/js/filesapp2.js", HTTP_GET, [this] { handleFilesAppJs(FilesAppJs2, FilesAppJs2CompressedSize); });
  server->on("/js/filesapp3.js", HTTP_GET, [this] { handleFilesAppJs(FilesAppJs3, FilesAppJs3CompressedSize); });
  server->on("/js/filesapp4.js", HTTP_GET, [this] { handleFilesAppJs(FilesAppJs4, FilesAppJs4CompressedSize); });
  server->on("/js/filesapp5.js", HTTP_GET, [this] { handleFilesAppJs(FilesAppJs5, FilesAppJs5CompressedSize); });
  server->on("/js/filesapp6.js", HTTP_GET, [this] { handleFilesAppJs(FilesAppJs6, FilesAppJs6CompressedSize); });
  server->on("/js/filesapp7.js", HTTP_GET, [this] { handleFilesAppJs(FilesAppJs7, FilesAppJs7CompressedSize); });
  server->on("/js/jszip.min.js", HTTP_GET, [this] { handleJszip(); });

  server->on("/api/status", HTTP_GET, [this] { handleStatus(); });
  server->on("/api/files", HTTP_GET, [this] { handleFileListData(); });
  server->on("/download", HTTP_GET, [this] { handleDownload(); });

  // Upload endpoint with special handling for multipart form data
  server->on("/upload", HTTP_POST, [this] { handleUploadPost(upload); }, [this] { handleUpload(upload); });

  // Create folder endpoint
  server->on("/mkdir", HTTP_POST, [this] { handleCreateFolder(); });

  // Rename file endpoint
  server->on("/rename", HTTP_POST, [this] { handleRename(); });

  // Move file endpoint
  server->on("/move", HTTP_POST, [this] { handleMove(); });

  // Delete file/folder endpoint
  server->on("/delete", HTTP_POST, [this] { handleDelete(); });

  // Settings endpoints
  server->on("/settings", HTTP_GET, [this] { handleSettingsPage(); });
  server->on("/api/settings", HTTP_GET, [this] { handleGetSettings(); });
  server->on("/api/settings", HTTP_POST, [this] { handlePostSettings(); });

  // Font management endpoints
  server->on("/fonts", HTTP_GET, [this] { handleFontsPage(); });
  server->on("/api/fonts", HTTP_GET, [this] { handleFontList(); });
  server->on("/api/fonts/upload", HTTP_POST, [this] { handleFontUpload(); }, [this] { handleFontUploadData(); });
  server->on("/api/fonts/delete", HTTP_POST, [this] { handleFontDelete(); });

  // OPDS server endpoints
  server->on("/api/opds", HTTP_GET, [this] { handleGetOpdsServers(); });
  server->on("/api/opds", HTTP_POST, [this] { handlePostOpdsServer(); });
  server->on("/api/opds/delete", HTTP_POST, [this] { handleDeleteOpdsServer(); });

  // Wi-Fi credential endpoints
  server->on("/api/wifi", HTTP_GET, [this] { handleGetWifiNetworks(); });
  server->on("/api/wifi", HTTP_POST, [this] { handlePostWifiNetwork(); });
  server->on("/api/wifi/delete", HTTP_POST, [this] { handleDeleteWifiNetwork(); });

  server->on("/snapshot", HTTP_GET, [this] { handleSnapshot(); });
  // Route A reverse-control: PC -> device command channel (HTTP POST).
  server->on("/api/cmd", HTTP_POST, [this] { handleApiCmd(); });
  server->onNotFound([this] { handleNotFound(); });
  LOG_DBG("WEB", "[MEM] Free heap after route setup: %d bytes", ESP.getFreeHeap());

  // Collect WebDAV headers and register handler
  const char* davHeaders[] = {"Depth", "Destination", "Overwrite", "If", "Lock-Token", "Timeout"};
  server->collectHeaders(davHeaders, 6);
  server->addHandler(new WebDAVHandler());  // Note: WebDAVHandler will be deleted by WebServer when server is stopped
  LOG_DBG("WEB", "WebDAV handler initialized");

  server->begin();

  // Start WebSocket server for fast binary uploads
  LOG_DBG("WEB", "Starting WebSocket server on port %d...", wsPort);
  wsServer.reset(new WebSocketsServer(wsPort));
  wsInstance = const_cast<CrossPointWebServer*>(this);
  wsServer->begin();
  wsServer->onEvent(wsEventCallback);
  LOG_DBG("WEB", "WebSocket server started");

  udpActive = udp.begin(LOCAL_UDP_PORT);
  LOG_DBG("WEB", "Discovery UDP %s on port %d", udpActive ? "enabled" : "failed", LOCAL_UDP_PORT);

  // All request handlers run on the task that calls handleClient(). Register
  // that task before any handler can call esp_task_wdt_reset().
  const esp_err_t watchdogResult = esp_task_wdt_add(nullptr);
  watchdogTaskRegistered = watchdogResult == ESP_OK;
  if (!watchdogTaskRegistered) {
    LOG_ERR("WEB", "Failed to register web server task with watchdog: %s", esp_err_to_name(watchdogResult));
  }

  running = true;

  LOG_DBG("WEB", "Web server started on port %d", port);
  // Show the correct IP based on network mode
  const String ipAddr = apMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
  LOG_DBG("WEB", "Access at http://%s/", ipAddr.c_str());
  LOG_DBG("WEB", "WebSocket at ws://%s:%d/", ipAddr.c_str(), wsPort);
  LOG_DBG("WEB", "[MEM] Free heap after server.begin(): %d bytes", ESP.getFreeHeap());
}

void CrossPointWebServer::abortWsUpload(const char* tag) {
  // Explicit close() required: file-scope global persists beyond function scope
  wsUploadFile.close();
  String filePath = wsUploadPath;
  if (!filePath.endsWith("/")) filePath += "/";
  filePath += wsUploadFileName;
  if (Storage.remove(filePath.c_str())) {
    LOG_DBG(tag, "Deleted incomplete upload: %s", filePath.c_str());
  } else {
    LOG_DBG(tag, "Failed to delete incomplete upload: %s", filePath.c_str());
  }
  // [2026-10-29 修复·崩溃根因] 显式断开本次上传的 WebSocket 客户端套接字:
  //   此前 abort 只关文件 + 复位标志, 但【不断开 WS 客户端】(如崩溃日志里的 fd 51),
  //   导致 wsServer->loop() 此后持续向已失效的 socket 写待发帧 → NetworkClient::write
  //   反复 EAGAIN(errno 11) → 在坏 socket 上阻塞/自旋数秒而不让出 loopTask → 触发 TWDT(5s) 重启。
  //   这里在复位标志前先记下客户端号并 disconnect; 已是 DISCONNECTED 状态再 disconnect 为幂等空操作, 安全。
  const uint8_t abortClient = wsUploadClientNum;
  wsUploadInProgress = false;
  wsUploadClientNum = 255;
  wsLastProgressSent = 0;
  if (wsServer && abortClient != 255) {
    wsServer->disconnect(abortClient);
  }
}

void CrossPointWebServer::stop() {
  if (!running || !server) {
    LOG_DBG("WEB", "stop() called but already stopped (running=%d, server=%p)", running, server.get());
    if (watchdogTaskRegistered) {
      esp_task_wdt_delete(nullptr);
      watchdogTaskRegistered = false;
    }
    return;
  }

  LOG_DBG("WEB", "STOP INITIATED - setting running=false first");
  running = false;  // Set this FIRST to prevent handleClient from using server

  LOG_DBG("WEB", "[MEM] Free heap before stop: %d bytes", ESP.getFreeHeap());

  // Close any in-progress WebSocket upload and remove partial file
  if (wsUploadInProgress && wsUploadFile) {
    abortWsUpload("WEB");
  }

  // Stop WebSocket server
  if (wsServer) {
    LOG_DBG("WEB", "Stopping WebSocket server...");
    wsServer->close();
    wsServer.reset();
    wsInstance = nullptr;
    LOG_DBG("WEB", "WebSocket server stopped");
  }

  if (udpActive) {
    udp.stop();
    udpActive = false;
  }

  // Brief delay to allow any in-flight handleClient() calls to complete
  delay(20);

  server->stop();
  LOG_DBG("WEB", "[MEM] Free heap after server->stop(): %d bytes", ESP.getFreeHeap());

  // Brief delay before deletion
  delay(10);

  server.reset();
  LOG_DBG("WEB", "Web server stopped and deleted");
  LOG_DBG("WEB", "[MEM] Free heap after delete server: %d bytes", ESP.getFreeHeap());

  if (watchdogTaskRegistered) {
    esp_task_wdt_delete(nullptr);
    watchdogTaskRegistered = false;
  }

  // Note: Static upload variables (uploadFileName, uploadPath, uploadError) are declared
  // later in the file and will be cleared when they go out of scope or on next upload
  LOG_DBG("WEB", "[MEM] Free heap final: %d bytes", ESP.getFreeHeap());
}

void CrossPointWebServer::handleClient() {
  static unsigned long lastDebugPrint = 0;

  // Check running flag FIRST before accessing server
  if (!running) {
    return;
  }

  // Double-check server pointer is valid
  if (!server) {
    LOG_DBG("WEB", "WARNING: handleClient called with null server!");
    return;
  }

  // Print debug every 10 seconds to confirm handleClient is being called
  if (millis() - lastDebugPrint > 10000) {
    LOG_DBG("WEB", "handleClient active, server running on port %d", port);
    lastDebugPrint = millis();
  }

  server->handleClient();

  // Handle WebSocket events
  // [2026-10-29 修复·防御] wsServer->loop() 内部会向各客户端 flush 待发帧; 若某客户端 socket
  //   已失效(fd 写反复 EAGAIN/errno 11)但仍留在 WS 客户端表, 单次 loop() 可能在坏 socket 上
  //   阻塞/自旋数秒而不让出 loopTask, 触发 TWDT(5s) 重启。用 TwdtSuspendGuard 临时退出看门狗
  //   监控(与 L633/L905 的 HTTP 发送路径同源保护); 根因已由 abortWsUpload() 的 disconnect 消除。
  if (wsServer) {
    TwdtSuspendGuard guard;
    wsServer->loop();
  }

  // Respond to discovery broadcasts
  if (udpActive) {
    int packetSize = udp.parsePacket();
    if (packetSize > 0) {
      char buffer[16];
      int len = udp.read(buffer, sizeof(buffer) - 1);
      if (len > 0) {
        buffer[len] = '\0';
        if (strcmp(buffer, "hello") == 0) {
          String hostname = WiFi.getHostname();
          if (hostname.isEmpty()) {
            hostname = "crosspoint";
          }
          String message = "crosspoint (on " + hostname + ");" + String(wsPort);
          udp.beginPacket(udp.remoteIP(), udp.remotePort());
          udp.write(reinterpret_cast<const uint8_t*>(message.c_str()), message.length());
          udp.endPacket();
        }
      }
    }
  }
}

CrossPointWebServer::WsUploadStatus CrossPointWebServer::getWsUploadStatus() const {
  WsUploadStatus status;
  status.inProgress = wsUploadInProgress;
  status.received = wsUploadReceived;
  status.total = wsUploadSize;
  status.filename = wsUploadFileName.c_str();
  status.lastCompleteName = wsLastCompleteName.c_str();
  status.lastCompleteSize = wsLastCompleteSize;
  status.lastCompleteAt = wsLastCompleteAt;
  return status;
}

// 作用: 把 flash(PROGMEM) 里的一段 gzip 数据【分块流式】发出去, 块间喂看门狗。
// 【为什么必须分块·关键】WebServer::send_P() 内部是一次性 client.write_P(全量),
//   即单次阻塞式 lwip_send(整个 48KB)。本项目运行时 DRAM 常只剩 ~15KB 且 largest 仅 ~7KB,
//   lwIP 为 48KB 分配 pbuf、等待 TCP 发送窗口会长时间阻塞, 而该路径【不喂看门狗】,
//   直接导致 loopTask 被 TWDT(5s) 判定饿死 -> reboot(实测 /files 必崩, /files gzip=48KB;
//   其余页面 1.4~5.8KB 未超阈值故正常)。分块后每块只发 kChunkSize 字节, 块间喂狗,
//   即使整体耗时数秒也不会触发 TWDT。
// 【入参】server      -- WebServer 指针。
//         contentType -- MIME 字符串(须为 flash 中的字面量, _prepareHeader 用 memccpy_P 读取)。
//         data        -- flash(PROGMEM) 数据首址。
//         len         -- 数据总字节数(用于 Content-Length)。
// 【返回值】无。
// 【作用】堆闸门触发时返回的小页面(约 400B)。刻意做得很小: 一次性 send 即可, 不走分块, 不额外占堆。
//   文案用英文(本项目 UI 文案统一英文)。
static const char kLowMemoryPage[] =
    "<html><head><meta charset=\"utf-8\"><title>Low memory</title></head>"
    "<body style=\"font-family:sans-serif;padding:24px\">"
    "<h3>Device is low on memory</h3>"
    "<p>This page could not be loaded because the device has insufficient free memory.</p>"
    "</body></html>";

// 【2026-09-20】低堆闸门阈值(字节), 与 sendProgmemChunks::kMinHeapForBigPage 同值。
// 用于 handleFileListData 的入口闸门: 可用堆低于此值时不发起流式 JSON 发送(避免低堆下
// sendContent 触发 EAGAIN/errno 11, 浏览器拿到残缺 JSON 或卡死), 直接降级返回低堆错误 JSON。
static constexpr int kHeapGateBytes = 20480;  // = sendProgmemChunks 的 20KB 闸门

static void sendProgmemChunks(WebServer* server, const char* contentType, const char* data, size_t len,
                              bool restartOnLowHeap = false) {
  // 【2026-08-31 三次修复·堆闸门】大页面发送前先查可用堆, 不足则立即返回小提示页, 不再尝试发大响应。
  //   背景: /files(48916B) 在 DRAM 只剩 ~8KB 时, TCP 发送窗口(TCP_SND_BUF=5744B)填满后收不到浏览器
  //   ACK, 单次 lwip_send 卡死 20s, 最终被 kSendBudgetMs 预算截断 —— 浏览器白等 20s 还拿到残缺响应。
  //   权衡: 宁可立刻明确失败(返回小页面), 也不要卡 20s 后再残缺失败。
  //   阈值依据: 代码注释记载"DRAM ~15KB / largest ~7KB 时 /files 已会长时间阻塞", 故取 20KB 作闸门,
  //   留约 5KB 余量; 拆掉 BLE 后空闲堆通常回到 50KB+, 正常场景不会误触发。
  // 【2026-09-01 低堆重启】restartOnLowHeap=true(PhoneTransferActivity 场景)时, 发完 503 兜底页后
  //   触发 silentRestartToPhoneTransfer(): 软重启整理堆碎片, 重启后跳过开机动画直达传书页。
  //   该函数内部自带防循环计数(超预算退回主页), 此处无需再判。
  constexpr size_t kBigPageBytes = 16384;    // 超过此大小视为"大页面", 受堆闸门保护
  constexpr int kMinHeapForBigPage = 20480;  // 发大页面要求的最小可用堆(20KB)
  if (len > kBigPageBytes) {
    const int freeHeap = ESP.getFreeHeap();
    if (freeHeap < kMinHeapForBigPage) {
      LOG_ERR("WEB", "low heap: skip %uB page (free=%d < %d), sending fallback page",
              (unsigned)len, freeHeap, (int)kMinHeapForBigPage);
      server->send(503, "text/html", kLowMemoryPage);  // 先给浏览器一个明确的错误页(小页面不占堆)
      // 作用: silentRestartToPhoneTransfer(reason) —— 低堆静默重启(不返回); 仅 PhoneTransfer 场景启用,
      //       重启前画"Loading"弹窗并写 RTC 日志环, 重启后由 main.cpp 路由直达传书页。
      if (restartOnLowHeap) {
        silentRestartToPhoneTransfer("big page blocked by heap gate");
      }
      return;
    }
  }
  armSendTimeout(server);  // 尽力而为: 支持的 lwIP 上多一层超时兜底; 不支持则静默跳过
  const unsigned long t0 = millis();

  // 【2026-08-31 二次修复】发送期间临时【退出】TWDT 监控(RAII 恢复) + 墙钟预算兜底。
  //   上一版"分块 + 块间喂狗"实测仍 6s TWDT(ELF def1493fc), 说明卡死发生在【单次 lwip_send 内部】:
  //   DRAM 枯竭时 lwIP 等 pbuf / 等 TCP 发送窗口可在一次调用内阻塞数秒, send() 不返回,
  //   夹在块与块之间的 resetTaskWatchdogIfSubscribed() 就【永远执行不到】→ 喂狗救不了本场景。
  //   (TaskWorker 也救不了: WebServer 的 _currentClient 绑定在 handler 调用栈上, handler 一返回
  //    socket 即被关闭, 详见 WebServer.cpp:482-487。)
  //   取舍: 期间若真死锁则 TWDT 检测不到, 故用 kSendBudgetMs 墙钟兜底 —— 超时即中断发送,
  //   宁可让浏览器拿到一个截断响应(连接会因 Content-Length 不符而报错), 也绝不让设备重启。
  constexpr unsigned long kSendBudgetMs = 45000;  // 单次响应发送的总墙钟预算(2026-10-10: 由 15s 提到 45s; 最大 JS 段 8627B 在 0.29KB/s 涓流下≈29.4s, 45s 留 ~50% 余量; 发送期间 TWDT 已暂停, 不会重启)
  size_t sent = 0;
  {
    TwdtSuspendGuard guard;  // 析构时自动 esp_task_wdt_add 恢复订阅

    server->sendHeader("Content-Encoding", "gzip");
    // 显式 Content-Length -> _prepareHeader 走非 chunked 分支:
    //   (a) 响应头带真实长度, 浏览器可显示进度;
    //   (b) sendContent_P 内 _chunked=false, 不再为每块 malloc(11) 拼 chunk 头(低内存下避免碎片)。
    server->setContentLength(len);
    server->send(200, contentType, "");  // content 为空 -> 只发响应头, 不会触发 chunked 终止块
    const unsigned long tHdr = millis() - t0;

    // 【块大小必须精确对齐 TCP_MSS=1436】(sdkconfig.e39p1:2669 CONFIG_LWIP_TCP_MSS=1436)。
    //   为什么"把块调小"反而更糟: lwIP 从预分配的 PBUF_POOL 取 pbuf, 单个 pbuf 1536B 足以装下
    //   一整个 MSS。故:
    //     - =1436 -> 一块 = 一个 TCP 段 = 一个 pbuf, 零分段、利用率最高(最优)
    //     - =1460(原值) -> 超过 MSS, 每块被拆成 1436+24 两段, pbuf 与 CPU 开销翻倍
    //     - =512 之类 -> 仍独占一个 1536B pbuf, 利用率仅 1/3, 且块数 34→96, 更慢更耗
    //   结论: 内存压力不靠缩小块解决, 而靠"对齐 MSS + 块间让出 CPU"。
    constexpr size_t kChunkSize = 1436;  // = CONFIG_LWIP_TCP_MSS
    for (size_t off = 0; off < len; off += kChunkSize) {
      const size_t n = (len - off < kChunkSize) ? (len - off) : kChunkSize;
      server->sendContent_P(data + off, n);
      sent += n;

      // 【关键】块间主动让出 CPU 给 lwIP 的 TCP/IP 任务:
      //   TCP_SND_BUF 仅 5744B(约 4 个 MSS, sdkconfig.e39p1:2673), 而 /files 有 48916B,
      //   必须靠"发送 -> 等浏览器 ACK -> 窗口释放"分 8~9 轮推进。若此处紧密循环不松手,
      //   lwIP 任务拿不到 CPU -> ACK 迟到 -> 发送窗口不释放 -> send() 长时间阻塞。
      //   代价仅 34 块 × 1ms ≈ 34ms, 可忽略。
      yield();
      delay(1);

      if (millis() - t0 > kSendBudgetMs) {
        LOG_ERR("WEB", "send budget exceeded: %u/%u bytes, aborting", (unsigned)sent, (unsigned)len);
        break;
      }
    }
    // 诊断: 总耗时 / 响应头耗时 / 堆水位 —— 下一轮据此判断是"慢"还是"死锁"
    LOG_ERR("WEB", "sent %u/%uB in %lums (hdr=%lums, heap=%d)",
            (unsigned)sent, (unsigned)len, millis() - t0, tHdr, ESP.getFreeHeap());
  }  // guard 析构 -> 恢复 TWDT 订阅
}

static void sendHtmlContent(WebServer* server, const char* data, size_t len, bool restartOnLowHeap = false) {
  sendProgmemChunks(server, "text/html", data, len, restartOnLowHeap);
}

void CrossPointWebServer::handleRoot() const {
  sendHtmlContent(server.get(), HomePageHtml, sizeof(HomePageHtml), lowHeapRestartEnabled_);
  LOG_DBG("WEB", "Served root page");
}

void CrossPointWebServer::handleJszip() const {
  // jszip gzip 后 28379B, 是本工程第二大的响应体(仅次于 /files 的 48916B)。
  // 同样走分块发送, 避免单次 lwip_send(28KB) 在低 DRAM 下阻塞到触发 TWDT。
  sendProgmemChunks(server.get(), "application/javascript", jszip_minJs, jszip_minJsCompressedSize,
                    lowHeapRestartEnabled_);
  LOG_ERR("WEB", "handleJszip: served jszip.min.js (%u bytes, chunked)",
          static_cast<unsigned>(jszip_minJsCompressedSize));
}

// 【2026-10-10】FileManager 外置 CSS(原内联 <style> 合并)。gzip 后约 6.9KB, 远低于
// 15s 单响应预算, 单独下发避免把样式塞进 /files 壳导致壳被截断。
void CrossPointWebServer::handleFilesCss() const {
  sendProgmemChunks(server.get(), "text/css", FilesCss, FilesCssCompressedSize, lowHeapRestartEnabled_);
  LOG_ERR("WEB", "handleFilesCss: served files.css (%u bytes, chunked)",
          static_cast<unsigned>(FilesCssCompressedSize));
}

// 【2026-10-10】FileManager 外置 app JS(原内联 <script> 按 acorn 顶层声明边界拆成
// 7 段, 每段 gzip <~6500B)。浏览器按 /js/filesapp1..7.js 顺序加载, 各段共享全局词法作用域,
// 末段含 hydrate() 引导启动。统一走分块发送, 每段独立享有 30s 预算。
void CrossPointWebServer::handleFilesAppJs(const char* data, size_t len) const {
  sendProgmemChunks(server.get(), "application/javascript", data, len, lowHeapRestartEnabled_);
  LOG_ERR("WEB", "handleFilesAppJs: served app js chunk (%u bytes, chunked)", static_cast<unsigned>(len));
}

void CrossPointWebServer::handleNotFound() const {
  // CORS preflight: routes are registered per-method, so OPTIONS requests land
  // here. The Access-Control-Allow-* headers are added by enableCORS().
  if (server->method() == HTTP_OPTIONS) {
    server->send(204, "text/plain", "");
    return;
  }

  // in AP mode, redirect unmatched browser/captive-portal requests to "/" so the OS auto-opens the browser
  // API requests (/api/*) still return 404 so XHR errors surface correctly
  // see https://en.wikipedia.org/wiki/Captive_portal#Detection
  if (apMode && !server->uri().startsWith("/api/")) {
    server->sendHeader("Location", "/", true);
    server->send(302, "text/plain", "");
    return;
  }

  String message = "404 Not Found\n\n";
  message += "URI: " + server->uri() + "\n";
  server->send(404, "text/plain", message);
}

void CrossPointWebServer::handleStatus() const {
  // Get correct IP based on AP vs STA mode
  const String ipAddr = apMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString();

  JsonDocument doc;
  doc["version"] = CROSSPOINT_VERSION;
  doc["ip"] = ipAddr;
  doc["mode"] = apMode ? "AP" : "STA";
  doc["rssi"] = apMode ? 0 : WiFi.RSSI();
  doc["freeHeap"] = ESP.getFreeHeap();
  doc["uptime"] = millis() / 1000;
  doc["serial"] = DeviceUtils::getSerialNumber();
  // [2026-09-08 新增] SD 卡空间(单位 MB), 供 FilesPage.html 顶部显示 "SD Card: xxxMB free / xxxMB total"。
  //   sdTotalBytes()/sdUsedBytes() 都是 O(1) 缓存读(used 有 20s TTL, 见 SDCardManager);
  //   卡未挂载时 total=0, 前端据此隐藏该行。free = total - used, used 只取一次避免 TTL 边界跳动。
  {
    const uint64_t sdTotalB = SdMan.sdTotalBytes();
    const uint64_t sdUsedB = (sdTotalB > 0) ? SdMan.sdUsedBytes() : 0;
    const uint64_t sdFreeB = (sdUsedB < sdTotalB) ? (sdTotalB - sdUsedB) : 0;
    constexpr uint64_t kMb = 1024ULL * 1024ULL;
    doc["sdTotalMB"] = static_cast<uint32_t>(sdTotalB / kMb);
    doc["sdFreeMB"] = static_cast<uint32_t>(sdFreeB / kMb);
  }
  String response;
  serializeJson(doc, response);
  server->send(200, "application/json", response);
}

void CrossPointWebServer::scanFiles(const char* path, const std::function<void(FileInfo)>& callback, bool* stopFlag) const {
  HalFile root = Storage.open(path);
  if (!root) {
    LOG_ERR("WEB", "scanFiles: failed to open dir: %s", path);
    return;
  }

  if (!root.isDirectory()) {
    LOG_ERR("WEB", "scanFiles: not a directory: %s", path);
    root.close();
    return;
  }

  LOG_ERR("WEB", "scanFiles: ENTER path=%s", path);

  HalFile file = root.openNextFile();
  char name[500];
  // 防御性护栏: 坏卡 / 损坏目录可能让 openNextFile() 枚举不前进而陷入死循环,
  // 表现为 /api/files 永不返回 -> 前端 File Manager 一直转圈。命中护栏即终止并打日志,
  // 既能诊断又能防止单线程服务器永久挂起(连其它请求都被饿死)。
  size_t count = 0;
  const unsigned long t0 = millis();
  while (file) {
    if (count > 5000 || (millis() - t0) > 8000 || (stopFlag && *stopFlag)) {
      const char* reason = (stopFlag && *stopFlag) ? "stopFlag"
                           : (count > 5000)        ? "count"
                                                   : "time";
      LOG_ERR("WEB", "scanFiles: ABORT guard hit (%s, count=%u, %lums) path=%s",
              reason, (unsigned)count, (unsigned long)(millis() - t0), path);
      file.close();
      break;
    }
    file.getName(name, sizeof(name));
    auto fileName = String(name);

    // Skip hidden items (starting with ".")
    bool shouldHide = !SETTINGS.showHiddenFiles && fileName.startsWith(".");

    // Check against explicitly hidden items list
    if (!shouldHide) {
      for (const auto* item : HIDDEN_ITEMS) {
        if (fileName.equals(item)) {
          shouldHide = true;
          break;
        }
      }
    }

    if (!shouldHide) {
      FileInfo info;
      info.name = fileName;
      info.isDirectory = file.isDirectory();

      if (info.isDirectory) {
        info.size = 0;
        info.isEpub = false;
      } else {
        info.size = file.size();
        info.isEpub = isEpubFile(info.name);
      }

      callback(info);
    }

    file.close();
    yield();                          // Yield to allow WiFi and other tasks to process during long scans
    resetTaskWatchdogIfSubscribed();  // Reset watchdog to prevent timeout on large directories
    file = root.openNextFile();
    count++;
  }
  LOG_ERR("WEB", "scanFiles: DONE path=%s entries=%u %lums",
          path, (unsigned)count, (unsigned long)(millis() - t0));
  root.close();
}

bool CrossPointWebServer::isEpubFile(const String& filename) const { return FsHelpers::hasEpubExtension(filename); }

void CrossPointWebServer::handleFileList() const {
  LOG_ERR("WEB", "handleFileList: serving /files page");
  // [2026-09-20 诊断] fileManager 打开瞬间实测 free / largest: 这是用户报 503/errno 11 的现场。
  //   若 largest 远小于 free(如 free=19KB 但 largest=9.9KB), 说明 52KB _prevFb 洞已被切碎,
  //   ~42KB 名义空闲但不可用 —— 根因是碎片化而非 _prevFb 未释放(对比 09-15 基线看是否 phase A 时序所致)。
  const size_t memDiagLargest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  LOG_DBG("WEB", "[MEM-DIAG] handleFileList entry: free=%d largest=%u fragmentedWaste=%d",
          ESP.getFreeHeap(), (unsigned)memDiagLargest,
          (int)(ESP.getFreeHeap() - (int)memDiagLargest));
  // /files 是最大页面(~48KB), 也是低堆闸门最常拦的一个 —— 透传重启开关(PhoneTransfer 场景)
  sendHtmlContent(server.get(), FilesPageHtml, sizeof(FilesPageHtml), lowHeapRestartEnabled_);
}

void CrossPointWebServer::handleFileListData() const {
  // Get current path from query string (default to root)
  String currentPath = "/";
  if (server->hasArg("path")) {
    currentPath = server->arg("path");
    // Ensure path starts with /
    if (!currentPath.startsWith("/")) {
      currentPath = "/" + currentPath;
    }
    // Remove trailing slash unless it's root
    if (currentPath.length() > 1 && currentPath.endsWith("/")) {
      currentPath = currentPath.substring(0, currentPath.length() - 1);
    }
  }

  LOG_ERR("WEB", "handleFileListData: ENTER path=%s", currentPath.c_str());

  // [2026-10-10 诊断→自愈] SD 卷未挂载处理。原逻辑只判 Storage.ready() 即返回 sd_not_ready,
  //   但若开机后台轮询(pollSdCardInBackground, 仅 5×~3s)因卡上电慢(~187s 窗口, 见 main.cpp)放弃,
  //   而用户直接经 WebServer 访问 /files(GET, 不进任何 Activity, 不会触发 requireSdCard 的按需挂载),
  //   则 ready() 恒 false -> /files 永久失败。这里与上传 b 方案 / requireSdCard 同口径: 先尝试补挂一次,
  //   仍失败才返回 sd_not_ready。
  //   Storage.ready() 仅读 SDCardManager::initialized 标志, 不碰硬件(见 HalStorage.h:17 / SDCardManager.cpp:118);
  //   Storage.begin() 在 e39p1 约 3.8s, 用 resetTaskWatchdogIfSubscribed() 包住防止 TWDT 饿死触发重启。
  resetTaskWatchdogIfSubscribed();
  if (!Storage.ready() && !Storage.begin()) {
    LOG_ERR("WEB", "handleFileListData: SD NOT READY and mount attempt failed, path=%s",
            currentPath.c_str());
    server->send(503, "application/json", "{\"error\":\"sd_not_ready\",\"files\":[]}");
    return;
  }
  resetTaskWatchdogIfSubscribed();

  // [2026-09-20 修复] 低堆闸门: /api/files 是流式 JSON, 体量随目录文件数增长(千文件≈60KB),
  //   与 /files(48KB) 同量级, 却【不经】sendProgmemChunks 的 20KB 闸门 —— 低堆下 sendContent 触发
  //   EAGAIN(errno 11: TCP 窗口满 / lwIP 拿不到 pbuf), 浏览器拿到残缺 JSON 或卡死。
  //   与 sendProgmemChunks 同策略(宁可立即明确失败, 也不在 ~8KB 堆下裸奔发送):
  //   入口查可用堆, 不足则直接返回 503 + 低堆错误 JSON, 前端据此提示"内存不足, 重试"。
  //   阈值取 kHeapGateBytes(20KB), 与 sendProgmemChunks 一致; DRAM 回收(-DNO_SESSION_CACHE)后
  //   总堆回到 ~301KB, 常态空闲 50KB+, 该闸门不会误触发, 仅在真低堆时兜底。
  if (ESP.getFreeHeap() < kHeapGateBytes) {
    LOG_ERR("WEB", "handleFileListData: low heap gate (free=%d < %d), returning error JSON",
            ESP.getFreeHeap(), (int)kHeapGateBytes);
    server->send(503, "application/json", "{\"error\":\"low_memory\",\"files\":[]}");
    return;
  }

  // 【2026-08-31 修复】/api/files 用 sendContent() 流式推送 JSON, 与 /files 的 send_P(全量) 同源:
  //   弱网下单次 lwip_send 可能在【一次调用内部】阻塞数秒(等 pbuf / 等 TCP 窗口), 而本工程 lwIP
  //   未启用 SO_SNDTIMEO(armSendTimeout 静默失败 errno 22)。块间 resetTaskWatchdogIfSubscribed()
  //   救不了"卡在单次 send 内部"的场景 -> TWDT 饿死 -> reboot(实测新建文件夹后浏览器刷新 /api/files 触发)。
  //   对策(沿用 sendProgmemChunks 的成熟方案):
  //     1) TwdtSuspendGuard: 发送期间临时退出 TWDT, 即使单次 send 阻塞数秒也不重启;
  //     2) 墙钟预算 kSendBudgetMs: 超时即中断发送, 宁可浏览器拿到截断 JSON, 也不让设备重启;
  //     3) 发送前查 client.connected(): 浏览器已断开(刷新/取消 fetch)则立即放弃, 不再傻等窗口。
  //   scanFiles 的 8s/5000 护栏 + 此处 stopFlag 双保险: 任一触发即停止枚举与发送。
  TwdtSuspendGuard guard;        // 析构自动恢复 TWDT 订阅
  armSendTimeout(server.get());  // 尽力而为: 支持的 lwIP 上多一层超时兜底
  server->setContentLength(CONTENT_LENGTH_UNKNOWN);
  server->send(200, "application/json", "");
  server->sendContent("[");
  char output[512];
  constexpr size_t outputSize = sizeof(output);
  bool seenFirst = false;
  JsonDocument doc;

  bool stopEarly = false;
  const unsigned long t0 = millis();
  constexpr unsigned long kSendBudgetMs = 45000;  // 单次响应发送的总墙钟预算(2026-10-10: 由 15s 提到 45s; 最大 JS 段 8627B 在 0.29KB/s 涓流下≈29.4s, 45s 留 ~50% 余量; 发送期间 TWDT 已暂停, 不会重启)

  scanFiles(currentPath.c_str(), [&](const FileInfo& info) mutable {
    if (stopEarly) return;
    resetTaskWatchdogIfSubscribed();  // 守卫生效期间为空操作, 无副作用
    doc.clear();
    doc["name"] = info.name;
    doc["size"] = info.size;
    doc["isDirectory"] = info.isDirectory;
    doc["isEpub"] = info.isEpub;

    const size_t written = serializeJson(doc, output, outputSize);
    if (written >= outputSize) {
      // JSON output truncated; skip this entry to avoid sending malformed JSON
      LOG_DBG("WEB", "Skipping file entry with oversized JSON for name: %s", info.name.c_str());
      return;
    }

    // 发送前双保险: 预算超时或对端已断开 -> 立即停止, 避免阻塞式 send 卡死 loopTask
    if (millis() - t0 > kSendBudgetMs) {
      LOG_ERR("WEB", "handleFileListData: send budget exceeded (%lums), aborting path=%s",
              (unsigned long)(millis() - t0), currentPath.c_str());
      stopEarly = true;
      return;
    }
    if (!server->client().connected()) {
      LOG_ERR("WEB", "handleFileListData: client disconnected, aborting path=%s", currentPath.c_str());
      stopEarly = true;
      return;
    }

    if (seenFirst) {
      server->sendContent(",");
    } else {
      seenFirst = true;
    }
    server->sendContent(output);
    yield();  // 让出 CPU 给 lwIP 任务, 释放 TCP 发送窗口, 降低单次 send 阻塞概率
  }, &stopEarly);

  // 仅在未提前中止时补上 JSON 收尾, 避免对已断开/超时的 socket 继续阻塞式写入
  if (!stopEarly && server->client().connected()) {
    server->sendContent("]");
    server->sendContent("");  // 空块结束流式响应
  }
  LOG_ERR("WEB", "handleFileListData: DONE path=%s stopEarly=%d", currentPath.c_str(), (int)stopEarly);
}

void CrossPointWebServer::handleDownload() const {
  if (!server->hasArg("path")) {
    server->send(400, "text/plain", "Missing path");
    return;
  }

  String itemPath = server->arg("path");
  if (itemPath.isEmpty() || itemPath == "/") {
    server->send(400, "text/plain", "Invalid path");
    return;
  }
  if (!itemPath.startsWith("/")) {
    itemPath = "/" + itemPath;
  }

  const String itemName = itemPath.substring(itemPath.lastIndexOf('/') + 1);
  if (itemName.startsWith(".")) {
    server->send(403, "text/plain", "Cannot access system files");
    return;
  }
  for (const auto* item : HIDDEN_ITEMS) {
    if (itemName.equals(item)) {
      server->send(403, "text/plain", "Cannot access protected items");
      return;
    }
  }

  if (!Storage.exists(itemPath.c_str())) {
    server->send(404, "text/plain", "Item not found");
    return;
  }

  HalFile file = Storage.open(itemPath.c_str());
  if (!file) {
    server->send(500, "text/plain", "Failed to open file");
    return;
  }
  if (file.isDirectory()) {
    file.close();
    server->send(400, "text/plain", "Path is a directory");
    return;
  }

  String contentType = "application/octet-stream";
  if (isEpubFile(itemPath)) {
    contentType = "application/epub+zip";
  }

  char nameBuf[128] = {0};
  String filename = "download";
  if (file.getName(nameBuf, sizeof(nameBuf))) {
    filename = nameBuf;
  }

  server->setContentLength(file.size());
  server->sendHeader("Content-Disposition", "attachment; filename=\"" + filename + "\"");
  server->send(200, contentType.c_str(), "");

  NetworkClient client = server->client();
  int to = kSendTimeoutMs;   // 弱网阻塞写最多等 2s 即放弃, 防止卡死 loopTask
  client.setSocketOption(SOL_SOCKET, SO_SNDTIMEO, &to, sizeof(to));
  const size_t chunkSize = 4096;
  uint8_t buffer[chunkSize];

  bool downloadOk = true;
  while (downloadOk && file.available()) {
    int result = file.read(buffer, chunkSize);
    if (result <= 0) break;
    size_t bytesRead = static_cast<size_t>(result);
    size_t totalWritten = 0;
    while (totalWritten < bytesRead) {
      resetTaskWatchdogIfSubscribed();
      size_t wrote = client.write(buffer + totalWritten, bytesRead - totalWritten);
      if (wrote == 0) {
        client.stop();   // 超时/EAGAIN: 真正关闭 fd, 防止连接积累
        downloadOk = false;
        break;
      }
      totalWritten += wrote;
    }
  }
  client.stop();   // 正常结束也显式关闭 fd, 立即释放资源
  file.close();
}

// Diagnostic counters for upload performance analysis
static unsigned long uploadStartTime = 0;
static unsigned long totalWriteTime = 0;
static size_t writeCount = 0;

static bool flushUploadBuffer(CrossPointWebServer::UploadState& state) {
  if (state.bufferPos > 0 && state.file) {
    resetTaskWatchdogIfSubscribed();  // Reset watchdog before potentially slow SD write
    const unsigned long writeStart = millis();
    const size_t written = state.file.write(state.buffer.data(), state.bufferPos);
    totalWriteTime += millis() - writeStart;
    writeCount++;
    resetTaskWatchdogIfSubscribed();  // Reset watchdog after SD write

    if (written != state.bufferPos) {
      LOG_DBG("WEB", "[UPLOAD] Buffer flush failed: expected %d, wrote %d", state.bufferPos, written);
      state.bufferPos = 0;
      return false;
    }
    state.bufferPos = 0;
  }
  return true;
}

void CrossPointWebServer::handleUpload(UploadState& state) const {
  static size_t lastLoggedSize = 0;

  // Reset watchdog at start of every upload callback - HTTP parsing can be slow
  resetTaskWatchdogIfSubscribed();

  // Safety check: ensure server is still valid
  if (!running || !server) {
    LOG_DBG("WEB", "[UPLOAD] ERROR: handleUpload called but server not running!");
    return;
  }

  const HTTPUpload& upload = server->upload();

  if (upload.status == UPLOAD_FILE_START) {
    // Reset watchdog - this is the critical 1% crash point
    resetTaskWatchdogIfSubscribed();

    state.fileName = upload.filename;
    state.size = 0;
    state.success = false;
    state.error = "";
    uploadStartTime = millis();
    lastLoggedSize = 0;
    state.bufferPos = 0;
    totalWriteTime = 0;
    writeCount = 0;

    // Get upload path from query parameter (defaults to root if not specified)
    // Note: We use query parameter instead of form data because multipart form
    // fields aren't available until after file upload completes
    if (server->hasArg("path")) {
      state.path = server->arg("path");
      // Ensure path starts with /
      if (!state.path.startsWith("/")) {
        state.path = "/" + state.path;
      }
      // Remove trailing slash unless it's root
      if (state.path.length() > 1 && state.path.endsWith("/")) {
        state.path = state.path.substring(0, state.path.length() - 1);
      }
    } else {
      state.path = "/";
    }

    LOG_DBG("WEB", "[UPLOAD] START: %s to path: %s", state.fileName.c_str(), state.path.c_str());
    LOG_DBG("WEB", "[UPLOAD] Free heap: %d bytes", ESP.getFreeHeap());

    String filePath = state.path;
    if (!filePath.endsWith("/")) filePath += "/";
    filePath += state.fileName;

    // [b 方案 2026-10-10] 上传起点先确认 SD 已挂; 未就绪尝试补挂一次(约 3.8s),
    //   仍失败则置 sd_not_ready, 让客户端整体重试(上传是流式长连接, 不能在流中途等卡就绪)。
    //   与 handleFileListData 的 sd_not_ready 闸门同口径, 避免误导成 "Failed to create file"。
    resetTaskWatchdogIfSubscribed();
    if (!Storage.ready() && !Storage.begin()) {
      LOG_ERR("WEB", "[UPLOAD] SD not ready and mount attempt failed: %s", filePath.c_str());
      state.error = "sd_not_ready";
      return;
    }
    resetTaskWatchdogIfSubscribed();

    // Check if file already exists - SD operations can be slow
    resetTaskWatchdogIfSubscribed();
    if (Storage.exists(filePath.c_str())) {
      state.error = "File already exists: " + state.fileName;
      LOG_DBG("WEB", "[UPLOAD] Collision: %s", filePath.c_str());
      return;
    }

    // Open file for writing - this can be slow due to FAT cluster allocation
    resetTaskWatchdogIfSubscribed();
    if (!Storage.openFileForWrite("WEB", filePath, state.file)) {
      state.error = "Failed to create file on SD card";
      LOG_DBG("WEB", "[UPLOAD] FAILED to create file: %s", filePath.c_str());
      return;
    }
    resetTaskWatchdogIfSubscribed();

    LOG_DBG("WEB", "[UPLOAD] File created successfully: %s", filePath.c_str());
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (state.file && state.error.isEmpty()) {
      // Buffer incoming data and flush when buffer is full
      // This reduces SD card write operations and improves throughput
      const uint8_t* data = upload.buf;
      size_t remaining = upload.currentSize;

      while (remaining > 0) {
        const size_t space = UploadState::UPLOAD_BUFFER_SIZE - state.bufferPos;
        const size_t toCopy = (remaining < space) ? remaining : space;

        memcpy(state.buffer.data() + state.bufferPos, data, toCopy);
        state.bufferPos += toCopy;
        data += toCopy;
        remaining -= toCopy;

        // Flush buffer when full
        if (state.bufferPos >= UploadState::UPLOAD_BUFFER_SIZE) {
          if (!flushUploadBuffer(state)) {
            state.error = "Failed to write to SD card - disk may be full";
            state.file.close();
            return;
          }
        }
      }

      state.size += upload.currentSize;

      // Log progress every 100KB
      if (state.size - lastLoggedSize >= 102400) {
        const unsigned long elapsed = millis() - uploadStartTime;
        const float kbps = (elapsed > 0) ? (state.size / 1024.0) / (elapsed / 1000.0) : 0;
        LOG_DBG("WEB", "[UPLOAD] %d bytes (%.1f KB), %.1f KB/s, %d writes", state.size, state.size / 1024.0, kbps,
                writeCount);
        lastLoggedSize = state.size;
      }
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (state.file) {
      // Flush any remaining buffered data
      if (!flushUploadBuffer(state)) {
        state.error = "Failed to write final data to SD card";
      }
      state.file.close();

      if (state.error.isEmpty()) {
        state.success = true;
        const unsigned long elapsed = millis() - uploadStartTime;
        const float avgKbps = (elapsed > 0) ? (state.size / 1024.0) / (elapsed / 1000.0) : 0;
        const float writePercent = (elapsed > 0) ? (totalWriteTime * 100.0 / elapsed) : 0;
        LOG_DBG("WEB", "[UPLOAD] Complete: %s (%d bytes in %lu ms, avg %.1f KB/s)", state.fileName.c_str(), state.size,
                elapsed, avgKbps);
        LOG_DBG("WEB", "[UPLOAD] Diagnostics: %d writes, total write time: %lu ms (%.1f%%)", writeCount, totalWriteTime,
                writePercent);

        // Clear epub cache after uploading the file
        String filePath = state.path;
        if (!filePath.endsWith("/")) filePath += "/";
        filePath += state.fileName;
        clearBookCache(filePath.c_str());
      }
    }
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    state.bufferPos = 0;  // Discard buffered data
    if (state.file) {
      state.file.close();
      // Try to delete the incomplete file
      String filePath = state.path;
      if (!filePath.endsWith("/")) filePath += "/";
      filePath += state.fileName;
      Storage.remove(filePath.c_str());
    }
    state.error = "Upload aborted";
    LOG_DBG("WEB", "Upload aborted");
  }
}

void CrossPointWebServer::handleUploadPost(UploadState& state) const {
  if (state.success) {
    server->send(200, "text/plain", "File uploaded successfully: " + state.fileName);
  } else {
    const String error = state.error.isEmpty() ? "Unknown error during upload" : state.error;
    server->send(400, "text/plain", error);
  }
}

void CrossPointWebServer::handleCreateFolder() const {
  // Get folder name from form data
  if (!server->hasArg("name")) {
    server->send(400, "text/plain", "Missing folder name");
    return;
  }

  const String folderName = server->arg("name");

  // Validate folder name
  if (folderName.isEmpty()) {
    server->send(400, "text/plain", "Folder name cannot be empty");
    return;
  }

  // Get parent path
  String parentPath = "/";
  if (server->hasArg("path")) {
    parentPath = server->arg("path");
    if (!parentPath.startsWith("/")) {
      parentPath = "/" + parentPath;
    }
    if (parentPath.length() > 1 && parentPath.endsWith("/")) {
      parentPath = parentPath.substring(0, parentPath.length() - 1);
    }
  }

  // Build full folder path
  String folderPath = parentPath;
  if (!folderPath.endsWith("/")) folderPath += "/";
  folderPath += folderName;

  LOG_DBG("WEB", "Creating folder: %s", folderPath.c_str());

  // Check if already exists
  if (Storage.exists(folderPath.c_str())) {
    server->send(400, "text/plain", "Folder already exists");
    return;
  }

  // Create the folder
  if (Storage.mkdir(folderPath.c_str())) {
    LOG_DBG("WEB", "Folder created successfully: %s", folderPath.c_str());
    server->send(200, "text/plain", "Folder created: " + folderName);
  } else {
    LOG_DBG("WEB", "Failed to create folder: %s", folderPath.c_str());
    server->send(500, "text/plain", "Failed to create folder");
  }
}

void CrossPointWebServer::handleRename() const {
  if (!server->hasArg("path") || !server->hasArg("name")) {
    server->send(400, "text/plain", "Missing path or new name");
    return;
  }

  String itemPath = normalizeWebPath(server->arg("path"));
  String newName = server->arg("name");
  newName.trim();

  if (itemPath.isEmpty() || itemPath == "/") {
    server->send(400, "text/plain", "Invalid path");
    return;
  }
  if (newName.isEmpty()) {
    server->send(400, "text/plain", "New name cannot be empty");
    return;
  }
  if (newName.indexOf('/') >= 0 || newName.indexOf('\\') >= 0) {
    server->send(400, "text/plain", "Invalid file name");
    return;
  }
  if (isProtectedItemName(newName)) {
    server->send(403, "text/plain", "Cannot rename to protected name");
    return;
  }

  const String itemName = itemPath.substring(itemPath.lastIndexOf('/') + 1);
  if (isProtectedItemName(itemName)) {
    server->send(403, "text/plain", "Cannot rename protected item");
    return;
  }
  if (newName == itemName) {
    server->send(200, "text/plain", "Name unchanged");
    return;
  }

  if (!Storage.exists(itemPath.c_str())) {
    server->send(404, "text/plain", "Item not found");
    return;
  }

  HalFile file = Storage.open(itemPath.c_str());
  if (!file) {
    server->send(500, "text/plain", "Failed to open file");
    return;
  }
  if (file.isDirectory()) {
    file.close();
    server->send(400, "text/plain", "Only files can be renamed");
    return;
  }

  String parentPath = itemPath.substring(0, itemPath.lastIndexOf('/'));
  if (parentPath.isEmpty()) {
    parentPath = "/";
  }
  String newPath = parentPath;
  if (!newPath.endsWith("/")) {
    newPath += "/";
  }
  newPath += newName;

  if (Storage.exists(newPath.c_str())) {
    file.close();
    server->send(409, "text/plain", "Target already exists");
    return;
  }

  clearBookCache(itemPath.c_str());
  const bool success = file.rename(newPath.c_str());
  file.close();

  if (success) {
    LOG_DBG("WEB", "Renamed file: %s -> %s", itemPath.c_str(), newPath.c_str());
    server->send(200, "text/plain", "Renamed successfully");
  } else {
    LOG_ERR("WEB", "Failed to rename file: %s -> %s", itemPath.c_str(), newPath.c_str());
    server->send(500, "text/plain", "Failed to rename file");
  }
}

void CrossPointWebServer::handleMove() const {
  if (!server->hasArg("path") || !server->hasArg("dest")) {
    server->send(400, "text/plain", "Missing path or destination");
    return;
  }

  String itemPath = normalizeWebPath(server->arg("path"));
  String destPath = normalizeWebPath(server->arg("dest"));

  if (itemPath.isEmpty() || itemPath == "/") {
    server->send(400, "text/plain", "Invalid path");
    return;
  }
  if (destPath.isEmpty()) {
    server->send(400, "text/plain", "Invalid destination");
    return;
  }

  const String itemName = itemPath.substring(itemPath.lastIndexOf('/') + 1);
  if (isProtectedItemName(itemName)) {
    server->send(403, "text/plain", "Cannot move protected item");
    return;
  }
  if (destPath != "/") {
    const String destName = destPath.substring(destPath.lastIndexOf('/') + 1);
    if (isProtectedItemName(destName)) {
      server->send(403, "text/plain", "Cannot move into protected folder");
      return;
    }
  }

  if (!Storage.exists(itemPath.c_str())) {
    server->send(404, "text/plain", "Item not found");
    return;
  }

  HalFile file = Storage.open(itemPath.c_str());
  if (!file) {
    server->send(500, "text/plain", "Failed to open file");
    return;
  }
  if (file.isDirectory()) {
    file.close();
    server->send(400, "text/plain", "Only files can be moved");
    return;
  }

  if (!Storage.exists(destPath.c_str())) {
    file.close();
    server->send(404, "text/plain", "Destination not found");
    return;
  }
  HalFile destDir = Storage.open(destPath.c_str());
  if (!destDir || !destDir.isDirectory()) {
    if (destDir) {
      destDir.close();
    }
    file.close();
    server->send(400, "text/plain", "Destination is not a folder");
    return;
  }
  destDir.close();

  String newPath = destPath;
  if (!newPath.endsWith("/")) {
    newPath += "/";
  }
  newPath += itemName;

  if (newPath == itemPath) {
    file.close();
    server->send(200, "text/plain", "Already in destination");
    return;
  }
  if (Storage.exists(newPath.c_str())) {
    file.close();
    server->send(409, "text/plain", "Target already exists");
    return;
  }

  clearBookCache(itemPath.c_str());
  const bool success = file.rename(newPath.c_str());
  file.close();

  if (success) {
    LOG_DBG("WEB", "Moved file: %s -> %s", itemPath.c_str(), newPath.c_str());
    server->send(200, "text/plain", "Moved successfully");
  } else {
    LOG_ERR("WEB", "Failed to move file: %s -> %s", itemPath.c_str(), newPath.c_str());
    server->send(500, "text/plain", "Failed to move file");
  }
}

// 作用: 【递归】删除一整棵目录树 —— 先删净子树(文件 remove / 子目录继续下钻), 最后 rmdir 自己。
// 【为什么必须迭代而非函数递归】深层目录树上做函数递归会爆 loopTask 的栈(本工程 loopTask 栈仅 8KB);
//   迭代式用【显式栈】把"待处理路径"放到堆上, 函数调用栈占用恒定。方案与 FileBrowserActivity 同源
//   (见 FileBrowserActivity.cpp:133-191), 保证两处删除语义一致。
// 【为什么必须逐条喂看门狗 + 墙钟预算】删除大目录树是成百上千次 SD 操作, 累计可达数秒; 本函数在
//   loopTask(已订阅 TWDT)上同步执行, 不喂狗会被 TWDT(5s) 判定饿死 -> reboot。每个条目喂一次狗,
//   并在超过 kDeleteBudgetMs 时中止 —— 宁可只删一部分并如实报错, 也不让设备重启。
//   注意: 这里与 sendProgmemChunks 不同, 【不需要】TwdtSuspendGuard —— 删除是"多次短操作累积",
//   每次 SD 调用都会返回, 块间喂狗有效(TWDT 卡死只在"单次调用内部阻塞"时喂狗才无效)。
// 【入参】rootPath -- 待删除的目录绝对路径(调用方已确认存在、且是目录、且通过了顶层保护校验)。
//         errOut   -- 失败时写入可读错误原因(英文, 供前端弹窗展示)。
// 【返回值】true = 整棵树删除成功; false = 出错或超出时间预算(已删部分【不会回滚】)。
static bool deletePathRecursive(const String& rootPath, String& errOut) {
  constexpr unsigned long kDeleteBudgetMs = 20000;  // 删除整棵树的总墙钟预算
  const unsigned long t0 = millis();

  // 栈帧: (路径, 是否后序)。postOrder=true 表示其所有子项已处理完, 本次轮到 rmdir 它自己。
  std::vector<std::pair<String, bool>> stack;
  stack.reserve(16);
  stack.push_back({rootPath, false});
  size_t deleted = 0;

  while (!stack.empty()) {
    resetTaskWatchdogIfSubscribed();  // 每轮喂狗, 防长删除饿死 TWDT
    if (millis() - t0 > kDeleteBudgetMs) {
      errOut = "delete timeout, " + String((unsigned long)deleted) + " items removed";
      return false;
    }

    String currentPath = std::move(stack.back().first);
    const bool postOrder = stack.back().second;
    stack.pop_back();

    if (postOrder) {
      if (!Storage.rmdir(currentPath.c_str())) {
        errOut = "rmdir failed: " + currentPath;
        return false;
      }
      deleted++;
      continue;
    }

    HalFile dir = Storage.open(currentPath.c_str());
    if (!dir || !dir.isDirectory()) {
      if (dir) dir.close();
      errOut = "cannot open dir: " + currentPath;
      return false;
    }

    // 先压"后序 rmdir 自己", 再压子项; 栈是 LIFO, 故子项必然先被处理完 —— 这就是后序遍历。
    stack.push_back({currentPath, true});

    dir.rewindDirectory();
    char name[512];  // SD 文件名上限(长文件名 255 字符 × UTF-8), 512 足够
    for (HalFile entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
      resetTaskWatchdogIfSubscribed();
      entry.getName(name, sizeof(name));
      // 跳过 "." / "..": 部分 FS 层会返回这两项, 它们不是真实条目; 若参与删除会误删父目录或死循环。
      if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        entry.close();
        continue;
      }

      String entryPath = currentPath;
      if (!entryPath.endsWith("/")) entryPath += "/";
      entryPath += name;

      const bool isDir = entry.isDirectory();
      entry.close();  // 必须先关句柄再删/下钻: FATFS 上打开着的文件无法删除

      if (isDir) {
        stack.push_back({entryPath, false});
      } else {
        clearBookCache(entryPath.c_str());
        if (!Storage.remove(entryPath.c_str())) {
          dir.close();
          errOut = "remove failed: " + entryPath;
          return false;
        }
        deleted++;
      }
    }
    dir.close();
  }
  return true;
}

void CrossPointWebServer::handleDelete() const {
  // To ensure backwards compatibility, plain `path` is mapped
  // to a single element JSON array.
  bool hasPathArg = server->hasArg("path");
  bool hasPathsArg = server->hasArg("paths");
  // Check 'paths' or `path` argument is provided
  if (!(hasPathArg || hasPathsArg)) {
    server->send(400, "text/plain", "Missing `path` or `paths` argument");
    return;
  }
  if (hasPathArg && hasPathsArg) {
    server->send(400, "text/plain", "Provide either 'path' or 'paths', not both");
    return;
  }

  // Parse paths
  String pathsArg;
  JsonDocument doc;
  DeserializationError error = DeserializationError(DeserializationError::Code::Ok);
  if (hasPathsArg) {
    pathsArg = server->arg("paths");
    error = deserializeJson(doc, pathsArg);
  } else {
    pathsArg = server->arg("path");
    doc.add(pathsArg);
  }
  if (error) {
    server->send(400, "text/plain", "Invalid paths format");
    return;
  }

  auto paths = doc.as<JsonArray>();
  if (paths.isNull() || paths.size() == 0) {
    server->send(400, "text/plain", "No paths provided");
    return;
  }

  // Iterate over paths and delete each item
  bool allSuccess = true;
  String failedItems;

  for (const auto& p : paths) {
    auto itemPath = p.as<String>();

    // Validate path
    if (itemPath.isEmpty() || itemPath == "/") {
      failedItems += itemPath + " (cannot delete root); ";
      allSuccess = false;
      continue;
    }

    // Ensure path starts with /
    if (!itemPath.startsWith("/")) {
      itemPath = "/" + itemPath;
    }

    // Security check: prevent deletion of protected items
    const String itemName = itemPath.substring(itemPath.lastIndexOf('/') + 1);

    // Hidden/system files are protected
    if (itemName.startsWith(".")) {
      failedItems += itemPath + " (hidden/system file); ";
      allSuccess = false;
      continue;
    }

    // Check against explicitly protected items
    bool isProtected = false;
    for (const auto* item : HIDDEN_ITEMS) {
      if (itemName.equals(item)) {
        isProtected = true;
        break;
      }
    }
    if (isProtected) {
      failedItems += itemPath + " (protected file); ";
      allSuccess = false;
      continue;
    }

    // Check if item exists
    if (!Storage.exists(itemPath.c_str())) {
      failedItems += itemPath + " (not found); ";
      allSuccess = false;
      continue;
    }

    // Decide whether it's a directory or file by opening it
    bool success = false;
    String err;
    HalFile f = Storage.open(itemPath.c_str());
    if (f && f.isDirectory()) {
      f.close();
      // 【2026-08-31】文件夹改为【递归删除】。原实现遇到非空目录直接报 "(folder not empty)" 拒绝删除,
      //   导致 /Android 这类含子目录的文件夹根本删不掉。现在先删净整棵子树再 rmdir 自己。
      //   注: 目录【内部】的隐藏文件不再豁免 —— 顶层条目的保护校验上面已做过; 若内部也套用豁免,
      //   子树里任何一个隐藏文件都会让 rmdir 失败, 等于把非空目录又变回删不掉。
      success = deletePathRecursive(itemPath, err);
      if (!success) {
        LOG_ERR("WEB", "recursive delete failed: %s -> %s", itemPath.c_str(), err.c_str());
      }
    } else {
      // It's a file (or couldn't open as dir) — remove file
      if (f) f.close();
      success = Storage.remove(itemPath.c_str());
      clearBookCache(itemPath.c_str());
      if (!success) err = "deletion failed";
    }

    if (!success) {
      failedItems += itemPath + " (" + err + "); ";
      allSuccess = false;
    }
  }

  if (allSuccess) {
    server->send(200, "text/plain", "All items deleted successfully");
  } else {
    server->send(500, "text/plain", "Failed to delete some items: " + failedItems);
  }
}

void CrossPointWebServer::handleSettingsPage() const {
  sendHtmlContent(server.get(), SettingsPageHtml, sizeof(SettingsPageHtml), lowHeapRestartEnabled_);
  LOG_DBG("WEB", "Served settings page");
}

void CrossPointWebServer::handleGetSettings() const {
  // Pass the SD font registry so the fontFamily setting's enumStringValues
  // includes SD-resident families — otherwise the web API only exposes the
  // three built-in fonts.
  const auto& settings = getSettingsList(&sdFontSystem.registry());

  server->setContentLength(CONTENT_LENGTH_UNKNOWN);
  server->send(200, "application/json", "");
  server->sendContent("[");

  char output[512];
  constexpr size_t outputSize = sizeof(output);
  bool seenFirst = false;
  JsonDocument doc;

  for (const auto& s : settings) {
    if (!s.key) continue;  // Skip ACTION-only entries

    doc.clear();
    doc["key"] = s.key;
    doc["name"] = I18N.get(s.nameId);
    doc["category"] = I18N.get(s.category);

    switch (s.type) {
      case SettingType::TOGGLE: {
        doc["type"] = "toggle";
        if (s.valuePtr) {
          doc["value"] = static_cast<int>(SETTINGS.*(s.valuePtr));
        }
        break;
      }
      case SettingType::ENUM: {
        doc["type"] = "enum";
        if (s.valuePtr) {
          doc["value"] = static_cast<int>(SETTINGS.*(s.valuePtr));
        } else if (s.valueGetter) {
          doc["value"] = static_cast<int>(s.valueGetter());
        }
        JsonArray options = doc["options"].to<JsonArray>();
        if (!s.enumStringValues.empty()) {
          for (const auto& opt : s.enumStringValues) {
            options.add(opt);
          }
        } else {
          for (const auto& opt : s.enumValues) {
            options.add(I18N.get(opt));
          }
        }
        break;
      }
      case SettingType::VALUE: {
        doc["type"] = "value";
        if (s.valuePtr) {
          doc["value"] = static_cast<int>(SETTINGS.*(s.valuePtr));
        }
        doc["min"] = s.valueRange.min;
        doc["max"] = s.valueRange.max;
        doc["step"] = s.valueRange.step;
        break;
      }
      case SettingType::STRING: {
        doc["type"] = "string";
        if (s.stringGetter) {
          doc["value"] = s.stringGetter();
        } else if (s.stringMaxLen > 0) {
          doc["value"] = reinterpret_cast<const char*>(&SETTINGS) + s.stringOffset;
        }
        break;
      }
      default:
        continue;
    }

    const size_t written = serializeJson(doc, output, outputSize);
    if (written >= outputSize) {
      LOG_DBG("WEB", "Skipping oversized setting JSON for: %s", s.key);
      continue;
    }

    if (seenFirst) {
      server->sendContent(",");
    } else {
      seenFirst = true;
    }
    server->sendContent(output);
  }

  server->sendContent("]");
  server->sendContent("");
  LOG_DBG("WEB", "Served settings API");
}

void CrossPointWebServer::handlePostSettings() {
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return;
  }

  const String body = server->arg("plain");
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    server->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
    return;
  }

  const auto& settings = getSettingsList(&sdFontSystem.registry());
  int applied = 0;

  for (const auto& s : settings) {
    if (!s.key) continue;
    if (!doc[s.key].is<JsonVariant>()) continue;

    switch (s.type) {
      case SettingType::TOGGLE: {
        const int val = doc[s.key].as<int>() ? 1 : 0;
        if (s.valuePtr) {
          SETTINGS.*(s.valuePtr) = val;
        }
        applied++;
        break;
      }
      case SettingType::ENUM: {
        const int val = doc[s.key].as<int>();
        const int maxVal = s.enumStringValues.empty() ? static_cast<int>(s.enumValues.size())
                                                      : static_cast<int>(s.enumStringValues.size());
        if (val >= 0 && val < maxVal) {
          if (s.valuePtr) {
            SETTINGS.*(s.valuePtr) = static_cast<uint8_t>(val);
          } else if (s.valueSetter) {
            s.valueSetter(static_cast<uint8_t>(val));
          }
          applied++;
        }
        break;
      }
      case SettingType::VALUE: {
        const int val = doc[s.key].as<int>();
        if (val >= s.valueRange.min && val <= s.valueRange.max) {
          if (s.valuePtr) {
            SETTINGS.*(s.valuePtr) = static_cast<uint8_t>(val);
          }
          applied++;
        }
        break;
      }
      case SettingType::STRING: {
        const std::string val = doc[s.key].as<std::string>();
        if (s.stringSetter) {
          s.stringSetter(val);
        } else if (s.stringMaxLen > 0) {
          char* ptr = reinterpret_cast<char*>(&SETTINGS) + s.stringOffset;
          strncpy(ptr, val.c_str(), s.stringMaxLen - 1);
          ptr[s.stringMaxLen - 1] = '\0';
        }
        applied++;
        break;
      }
      default:
        break;
    }
  }

  SETTINGS.saveToFile();

  LOG_DBG("WEB", "Applied %d setting(s)", applied);
  server->send(200, "text/plain", String("Applied ") + String(applied) + " setting(s)");
}

// ---- OPDS Server API ----

void CrossPointWebServer::handleGetOpdsServers() const {
  const auto& servers = OPDS_STORE.getServers();

  // Stream JSON array incrementally to avoid allocating the full response in memory
  server->setContentLength(CONTENT_LENGTH_UNKNOWN);
  server->send(200, "application/json", "");
  server->sendContent("[");

  char output[512];
  constexpr size_t outputSize = sizeof(output);
  JsonDocument doc;

  for (size_t i = 0; i < servers.size(); i++) {
    doc.clear();
    doc["index"] = i;
    doc["name"] = servers[i].name;
    doc["url"] = servers[i].url;
    doc["username"] = servers[i].username;
    // Never expose passwords over the API — only indicate whether one is set
    doc["hasPassword"] = !servers[i].password.empty();

    const size_t written = serializeJson(doc, output, outputSize);
    if (written >= outputSize) continue;

    if (i > 0) server->sendContent(",");
    server->sendContent(output);
  }

  server->sendContent("]");
  server->sendContent("");
  LOG_DBG("WEB", "Served OPDS servers API (%zu servers)", servers.size());
}

void CrossPointWebServer::handlePostOpdsServer() {
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return;
  }

  const String body = server->arg("plain");
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    server->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
    return;
  }

  OpdsServer opdsServer;
  opdsServer.name = doc["name"] | std::string("");
  opdsServer.url = doc["url"] | std::string("");
  opdsServer.username = doc["username"] | std::string("");

  // The password field is optional in the JSON payload. When absent (vs. present but empty),
  // we preserve the existing password — the web UI omits it when the user hasn't changed it.
  bool hasPasswordField = doc["password"].is<const char*>() || doc["password"].is<std::string>();
  std::string password = doc["password"] | std::string("");

  if (doc["index"].is<int>()) {
    int idx = doc["index"].as<int>();
    if (idx < 0 || idx >= static_cast<int>(OPDS_STORE.getCount())) {
      server->send(400, "text/plain", "Invalid server index");
      return;
    }
    // Preserve existing password if not explicitly provided
    if (!hasPasswordField) {
      const auto* existing = OPDS_STORE.getServer(static_cast<size_t>(idx));
      if (existing) password = existing->password;
    }
    opdsServer.password = password;
    OPDS_STORE.updateServer(static_cast<size_t>(idx), opdsServer);
    LOG_DBG("WEB", "Updated OPDS server at index %d", idx);
  } else {
    opdsServer.password = password;
    if (!OPDS_STORE.addServer(opdsServer)) {
      server->send(400, "text/plain", "Cannot add server (limit reached)");
      return;
    }
    LOG_DBG("WEB", "Added new OPDS server: %s", opdsServer.name.c_str());
  }

  server->send(200, "text/plain", "OK");
}

// Uses POST (not HTTP DELETE) because ESP32 WebServer doesn't support DELETE with body.
void CrossPointWebServer::handleDeleteOpdsServer() {
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return;
  }

  const String body = server->arg("plain");
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    server->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
    return;
  }

  if (!doc["index"].is<int>()) {
    server->send(400, "text/plain", "Missing index");
    return;
  }

  int idx = doc["index"].as<int>();
  if (idx < 0 || idx >= static_cast<int>(OPDS_STORE.getCount())) {
    server->send(400, "text/plain", "Invalid server index");
    return;
  }

  OPDS_STORE.removeServer(static_cast<size_t>(idx));
  LOG_DBG("WEB", "Deleted OPDS server at index %d", idx);
  server->send(200, "text/plain", "OK");
}

// ---- Wi-Fi Credentials API ----

void CrossPointWebServer::handleGetWifiNetworks() const {
  const auto& credentials = WIFI_STORE.getCredentials();
  const std::string& lastConnectedSsid = WIFI_STORE.getLastConnectedSsid();

  // Stream JSON array incrementally to avoid allocating the full response in memory
  server->setContentLength(CONTENT_LENGTH_UNKNOWN);
  server->send(200, "application/json", "");
  server->sendContent("[");

  char output[320];
  constexpr size_t outputSize = sizeof(output);
  JsonDocument doc;

  for (size_t i = 0; i < credentials.size(); i++) {
    doc.clear();
    doc["index"] = i;
    doc["ssid"] = credentials[i].ssid;
    // Never expose Wi-Fi passwords over the API — only indicate whether one is set
    doc["hasPassword"] = !credentials[i].password.empty();
    doc["isLastConnected"] = credentials[i].ssid == lastConnectedSsid;

    const size_t written = serializeJson(doc, output, outputSize);
    if (written >= outputSize) continue;

    if (i > 0) server->sendContent(",");
    server->sendContent(output);
  }

  server->sendContent("]");
  server->sendContent("");
  LOG_DBG("WEB", "Served Wi-Fi credentials API (%zu network(s))", credentials.size());
}

void CrossPointWebServer::handlePostWifiNetwork() {
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return;
  }

  const String body = server->arg("plain");
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    server->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
    return;
  }

  std::string ssid = doc["ssid"] | std::string("");
  if (ssid.empty()) {
    server->send(400, "text/plain", "SSID is required");
    return;
  }

  // The password field is optional in the JSON payload. When absent (vs. present but empty),
  // preserve the existing password for updates. Empty passwords are valid for open networks.
  bool hasPasswordField = doc["password"].is<const char*>() || doc["password"].is<std::string>();
  std::string password = doc["password"] | std::string("");

  if (doc["index"].is<int>()) {
    int idx = doc["index"].as<int>();
    const auto& credentials = WIFI_STORE.getCredentials();
    if (idx < 0 || idx >= static_cast<int>(credentials.size())) {
      server->send(400, "text/plain", "Invalid network index");
      return;
    }

    const std::string oldSsid = credentials[static_cast<size_t>(idx)].ssid;
    if (!hasPasswordField) {
      password = credentials[static_cast<size_t>(idx)].password;
    }

    bool ok = true;
    if (oldSsid != ssid) {
      ok = WIFI_STORE.removeCredential(oldSsid) && WIFI_STORE.addCredential(ssid, password);
    } else {
      ok = WIFI_STORE.addCredential(ssid, password);
    }

    if (!ok) {
      server->send(400, "text/plain", "Failed to update Wi-Fi network");
      return;
    }

    LOG_DBG("WEB", "Updated Wi-Fi network at index %d (SSID: %s)", idx, ssid.c_str());
  } else {
    if (!WIFI_STORE.addCredential(ssid, password)) {
      server->send(400, "text/plain", "Cannot add network (limit reached)");
      return;
    }
    LOG_DBG("WEB", "Added Wi-Fi network: %s", ssid.c_str());
  }

  server->send(200, "text/plain", "OK");
}

// Uses POST (not HTTP DELETE) because ESP32 WebServer doesn't support DELETE with body.
void CrossPointWebServer::handleDeleteWifiNetwork() {
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return;
  }

  const String body = server->arg("plain");
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    server->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
    return;
  }

  if (!doc["index"].is<int>()) {
    server->send(400, "text/plain", "Missing index");
    return;
  }

  int idx = doc["index"].as<int>();
  const auto& credentials = WIFI_STORE.getCredentials();
  if (idx < 0 || idx >= static_cast<int>(credentials.size())) {
    server->send(400, "text/plain", "Invalid network index");
    return;
  }

  const std::string ssid = credentials[static_cast<size_t>(idx)].ssid;
  if (!WIFI_STORE.removeCredential(ssid)) {
    server->send(400, "text/plain", "Failed to delete Wi-Fi network");
    return;
  }

  LOG_DBG("WEB", "Deleted Wi-Fi network at index %d (SSID: %s)", idx, ssid.c_str());
  server->send(200, "text/plain", "OK");
}

// WebSocket callback trampoline
void CrossPointWebServer::wsEventCallback(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  if (wsInstance) {
    wsInstance->onWebSocketEvent(num, type, payload, length);
  }
}

// WebSocket event handler for fast binary uploads
// Protocol:
//   1. Client sends TEXT message: "START:<filename>:<size>:<path>"
//   2. Client sends BINARY messages with file data chunks
//   3. Server sends TEXT "PROGRESS:<received>:<total>" after each chunk
//   4. Server sends TEXT "DONE" or "ERROR:<message>" when complete
void CrossPointWebServer::onWebSocketEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_DISCONNECTED:
      LOG_DBG("WS", "Client %u disconnected", num);
      // Only clean up if this is the client that owns the active upload.
      // A new client may have already started a fresh upload before this
      // DISCONNECTED event fires (race condition on quick cancel + retry).
      if (num == wsUploadClientNum && wsUploadInProgress && wsUploadFile) {
        abortWsUpload("WS");
      }
      break;

    case WStype_CONNECTED: {
      LOG_DBG("WS", "Client %u connected", num);
      break;
    }

    case WStype_TEXT: {
      // Parse control messages
      String msg = String((char*)payload);
      LOG_DBG("WS", "Text from client %u: %s", num, msg.c_str());

      if (msg.startsWith("START:")) {
        // Reject any START while an upload is already active to prevent
        // leaking the open wsUploadFile handle (owning client re-START included)
        if (wsUploadInProgress) {
          wsServer->sendTXT(num, "ERROR:Upload already in progress");
          break;
        }

        // Parse: START:<filename>:<size>:<path>
        int firstColon = msg.indexOf(':', 6);
        int secondColon = msg.indexOf(':', firstColon + 1);

        if (firstColon > 0 && secondColon > 0) {
          wsUploadFileName = msg.substring(6, firstColon);
          String sizeToken = msg.substring(firstColon + 1, secondColon);
          bool sizeValid = sizeToken.length() > 0;
          int digitStart = (sizeValid && sizeToken[0] == '+') ? 1 : 0;
          if (digitStart > 0 && sizeToken.length() < 2) sizeValid = false;
          for (int i = digitStart; i < (int)sizeToken.length() && sizeValid; i++) {
            if (!isdigit((unsigned char)sizeToken[i])) sizeValid = false;
          }
          if (!sizeValid) {
            LOG_DBG("WS", "START rejected: invalid size token '%s'", sizeToken.c_str());
            wsServer->sendTXT(num, "ERROR:Invalid START format");
            return;
          }
          wsUploadSize = sizeToken.toInt();
          wsUploadPath = msg.substring(secondColon + 1);
          wsUploadReceived = 0;
          wsLastProgressSent = 0;
          wsUploadStartTime = millis();

          // Ensure path is valid
          if (!wsUploadPath.startsWith("/")) wsUploadPath = "/" + wsUploadPath;
          if (wsUploadPath.length() > 1 && wsUploadPath.endsWith("/")) {
            wsUploadPath = wsUploadPath.substring(0, wsUploadPath.length() - 1);
          }

          String filePath = wsUploadPath;
          if (!filePath.endsWith("/")) filePath += "/";
          filePath += wsUploadFileName;

          // [b 方案 2026-10-10] 上传起点先确认 SD 已挂; 未就绪尝试补挂一次, 仍失败给 sd_not_ready 让客户端重试
          resetTaskWatchdogIfSubscribed();
          if (!Storage.ready() && !Storage.begin()) {
            LOG_ERR("WS", "Upload blocked: SD not ready and mount attempt failed: %s", filePath.c_str());
            wsServer->sendTXT(num, "ERROR:sd_not_ready");
            wsUploadInProgress = false;
            wsUploadClientNum = 255;
            return;
          }

          resetTaskWatchdogIfSubscribed();
          if (Storage.exists(filePath.c_str())) {
            LOG_DBG("WS", "Upload collision: %s", filePath.c_str());
            wsServer->sendTXT(num, "ERROR:File already exists: " + wsUploadFileName);
            return;
          }

          LOG_DBG("WS", "Starting upload: %s (%d bytes) to %s", wsUploadFileName.c_str(), wsUploadSize,
                  filePath.c_str());

          // Open file for writing
          resetTaskWatchdogIfSubscribed();
          if (!Storage.openFileForWrite("WS", filePath, wsUploadFile)) {
            wsServer->sendTXT(num, "ERROR:Failed to create file");
            wsUploadInProgress = false;
            wsUploadClientNum = 255;
            return;
          }
          resetTaskWatchdogIfSubscribed();

          // Zero-byte upload: complete immediately without waiting for BIN frames
          if (wsUploadSize == 0) {
            // Explicit close() required: file-scope global persists beyond function scope
            wsUploadFile.close();
            wsLastCompleteName = wsUploadFileName;
            wsLastCompleteSize = 0;
            wsLastCompleteAt = millis();
            LOG_DBG("WS", "Zero-byte upload complete: %s", filePath.c_str());
            clearBookCache(filePath.c_str());
            wsServer->sendTXT(num, "DONE");
            wsLastProgressSent = 0;
            break;
          }

          wsUploadClientNum = num;
          wsUploadInProgress = true;
          wsServer->sendTXT(num, "READY");
        } else {
          wsServer->sendTXT(num, "ERROR:Invalid START format");
        }
      }
      break;
    }

    case WStype_BIN: {
      if (!wsUploadInProgress || !wsUploadFile || num != wsUploadClientNum) {
        wsServer->sendTXT(num, "ERROR:No upload in progress");
        return;
      }

      // Write binary data directly to file
      size_t remaining = wsUploadSize - wsUploadReceived;
      if (length > remaining) {
        abortWsUpload("WS");
        wsServer->sendTXT(num, "ERROR:Upload overflow");
        return;
      }
      resetTaskWatchdogIfSubscribed();
      size_t written = wsUploadFile.write(payload, length);
      resetTaskWatchdogIfSubscribed();

      if (written != length) {
        abortWsUpload("WS");
        wsServer->sendTXT(num, "ERROR:Write failed - disk full?");
        return;
      }

      wsUploadReceived += written;

      // Send progress update (every 64KB or at end)
      if (wsUploadReceived - wsLastProgressSent >= 65536 || wsUploadReceived >= wsUploadSize) {
        String progress = "PROGRESS:" + String(wsUploadReceived) + ":" + String(wsUploadSize);
        wsServer->sendTXT(num, progress);
        wsLastProgressSent = wsUploadReceived;
      }

      // Check if upload complete
      if (wsUploadReceived >= wsUploadSize) {
        // Explicit close() required: file-scope global persists beyond function scope
        wsUploadFile.close();
        wsUploadInProgress = false;
        wsUploadClientNum = 255;

        wsLastCompleteName = wsUploadFileName;
        wsLastCompleteSize = wsUploadSize;
        wsLastCompleteAt = millis();

        unsigned long elapsed = millis() - wsUploadStartTime;
        float kbps = (elapsed > 0) ? (wsUploadSize / 1024.0) / (elapsed / 1000.0) : 0;

        LOG_DBG("WS", "Upload complete: %s (%d bytes in %lu ms, %.1f KB/s)", wsUploadFileName.c_str(), wsUploadSize,
                elapsed, kbps);

        // Clear epub cache after uploading the file
        String filePath = wsUploadPath;
        if (!filePath.endsWith("/")) filePath += "/";
        filePath += wsUploadFileName;
        clearBookCache(filePath.c_str());

        wsServer->sendTXT(num, "DONE");
        wsLastProgressSent = 0;
      }
      break;
    }

    default:
      break;
  }
}

// --- Font management handlers ---

void CrossPointWebServer::handleFontsPage() const {
  sendHtmlContent(server.get(), FontsPageHtml, sizeof(FontsPageHtml), lowHeapRestartEnabled_);
  LOG_DBG("WEB", "Served fonts page");
}

void CrossPointWebServer::handleFontList() const {
  // Pick up any uploads/deletes that happened since the last reader load.
  const_cast<SdCardFontSystem&>(sdFontSystem).refreshIfDirty();
  const auto& families = sdFontSystem.registry().getFamilies();

  JsonDocument doc;
  JsonArray arr = doc["families"].to<JsonArray>();
  doc["maxFamilies"] = SdCardFontRegistry::MAX_SD_FAMILIES;

  for (const auto& family : families) {
    JsonObject fObj = arr.add<JsonObject>();
    fObj["name"] = family.name;

    JsonArray sizes = fObj["sizes"].to<JsonArray>();
    for (uint8_t s : family.availableSizes()) {
      sizes.add(s);
    }

    JsonArray files = fObj["files"].to<JsonArray>();
    for (const auto& file : family.files) {
      JsonObject fileObj = files.add<JsonObject>();
      // Extract filename from full path
      const char* name = strrchr(file.path.c_str(), '/');
      fileObj["name"] = name ? name + 1 : file.path.c_str();

      // Stat the file for size
      HalFile f;
      if (Storage.openFileForRead("WEB", file.path.c_str(), f)) {
        fileObj["size"] = static_cast<unsigned long>(f.size());
        f.close();
      } else {
        fileObj["size"] = 0;
      }
    }
  }

  String json;
  serializeJson(doc, json);
  server->send(200, "application/json", json);
}

void CrossPointWebServer::handleFontUploadData() {
  HTTPUpload& upload = server->upload();

  switch (upload.status) {
    case UPLOAD_FILE_START: {
      resetTaskWatchdogIfSubscribed();
      String family = server->arg("family");
      fontUpload.file = HalFile();
      fontUpload.familyName.clear();
      fontUpload.filePath.clear();
      fontUpload.valid = false;
      fontUpload.magicChecked = false;
      fontUpload.bytesWritten = 0;
      fontUpload.bufferPos = 0;

      if (!FontInstaller::isValidFamilyName(family.c_str())) {
        LOG_ERR("WEB", "Invalid font family name: %s", family.c_str());
        break;
      }

      String filename = upload.filename;
      filename.replace(' ', '_');
      // Validate filename: rejects path traversal (../, /, \) and enforces
      // a .cpfont basename of alphanumeric + hyphen + underscore. Without
      // this an attacker could supply "../../.crosspoint/settings.json" as
      // a "filename" and have it written outside the fonts directory.
      if (!FontInstaller::isValidCpfontFilename(filename.c_str())) {
        LOG_ERR("WEB", "Invalid font filename: %s", filename.c_str());
        break;
      }

      fontUpload.familyName = family.c_str();

      // Create a temporary FontInstaller for directory creation
      FontInstaller installer(sdFontSystem.registry());
      if (!installer.ensureFamilyDir(family.c_str())) {
        LOG_ERR("WEB", "Failed to create font family dir");
        break;
      }

      char path[128];
      FontInstaller::buildFontPath(family.c_str(), filename.c_str(), path, sizeof(path));
      fontUpload.filePath = path;

      // [2026-09-14 abort 修复] 上传缓冲改懒分配(构造函数不再 eager resize):
      //   堆不足时拒绝本次上传(返回错误), 而不是让 vector resize 在构造期抛 bad_alloc → 整机 abort。
      if (!fontUpload.ensureBuffer()) {
        LOG_ERR("WEB", "Font upload rejected: low heap (%d bytes free)", ESP.getFreeHeap());
        break;
      }

      // [b 方案 2026-10-10] 上传起点先确认 SD 已挂; 未就绪尝试补挂一次, 仍失败放弃本次上传(客户端重试)
      resetTaskWatchdogIfSubscribed();
      if (!Storage.ready() && !Storage.begin()) {
        LOG_ERR("WEB", "Font upload blocked: SD not ready and mount attempt failed: %s", path);
        break;
      }
      resetTaskWatchdogIfSubscribed();

      if (!Storage.openFileForWrite("WEB", path, fontUpload.file)) {
        LOG_ERR("WEB", "Failed to open font file for write: %s", path);
        break;
      }

      fontUpload.valid = true;
      LOG_DBG("WEB", "Font upload started: %s -> %s", filename.c_str(), path);
      break;
    }

    case UPLOAD_FILE_WRITE: {
      if (!fontUpload.valid) break;
      resetTaskWatchdogIfSubscribed();

      // Validate magic bytes on first chunk only
      if (!fontUpload.magicChecked && upload.currentSize >= 8) {
        if (memcmp(upload.buf, "CPFONT\0\0", 8) != 0) {
          LOG_ERR("WEB", "Invalid .cpfont magic bytes");
          fontUpload.valid = false;
          break;
        }
        fontUpload.magicChecked = true;
      }

      // Buffer writes for efficiency
      size_t remaining = upload.currentSize;
      const uint8_t* src = upload.buf;
      while (remaining > 0) {
        size_t space = FontUploadState::BUFFER_SIZE - fontUpload.bufferPos;
        size_t chunk = (remaining < space) ? remaining : space;
        memcpy(fontUpload.buffer.data() + fontUpload.bufferPos, src, chunk);
        fontUpload.bufferPos += chunk;
        src += chunk;
        remaining -= chunk;

        if (fontUpload.bufferPos >= FontUploadState::BUFFER_SIZE) {
          fontUpload.file.write(fontUpload.buffer.data(), fontUpload.bufferPos);
          fontUpload.bytesWritten += fontUpload.bufferPos;
          fontUpload.bufferPos = 0;
          resetTaskWatchdogIfSubscribed();
        }
      }
      break;
    }

    case UPLOAD_FILE_END: {
      // Flush remaining buffer
      if (fontUpload.valid && fontUpload.bufferPos > 0) {
        fontUpload.file.write(fontUpload.buffer.data(), fontUpload.bufferPos);
        fontUpload.bytesWritten += fontUpload.bufferPos;
        fontUpload.bufferPos = 0;
      }
      if (fontUpload.file.isOpen()) {
        fontUpload.file.close();
      }

      if (!fontUpload.valid && !fontUpload.filePath.empty()) {
        Storage.remove(fontUpload.filePath.c_str());
      }

      LOG_DBG("WEB", "Font upload end: valid=%d, %zu bytes", fontUpload.valid, fontUpload.bytesWritten);
      break;
    }

    case UPLOAD_FILE_ABORTED: {
      if (fontUpload.file) {
        fontUpload.file.close();
      }
      if (!fontUpload.filePath.empty()) {
        Storage.remove(fontUpload.filePath.c_str());
      }
      fontUpload.valid = false;
      LOG_DBG("WEB", "Font upload aborted");
      break;
    }
  }
}

void CrossPointWebServer::handleFontUpload() {
  if (fontUpload.valid) {
    sdFontSystem.markRegistryDirty();
    server->send(200, "application/json", "{\"ok\":true}");
    LOG_DBG("WEB", "Font upload complete: %s", fontUpload.filePath.c_str());
  } else {
    server->send(400, "application/json", "{\"error\":\"Invalid .cpfont file\"}");
  }
}

void CrossPointWebServer::handleFontDelete() {
  String body = server->arg("plain");
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, body);

  if (err || !doc["family"].is<const char*>()) {
    server->send(400, "application/json", "{\"error\":\"Invalid request\"}");
    return;
  }

  const char* familyName = doc["family"];
  FontInstaller installer(sdFontSystem.registry());
  auto result = installer.deleteFamily(familyName);

  if (result == FontInstaller::Error::OK) {
    sdFontSystem.markRegistryDirty();
    server->send(200, "application/json", "{\"ok\":true}");
    LOG_DBG("WEB", "Deleted font family: %s", familyName);
  } else {
    server->send(500, "application/json", "{\"error\":\"Delete failed\"}");
    LOG_ERR("WEB", "Failed to delete font family: %s", familyName);
  }
}
