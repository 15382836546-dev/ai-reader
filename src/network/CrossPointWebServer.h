#pragma once

#include <HalStorage.h>
#include <NetworkUdp.h>
#include <WebServer.h>
#include <WebSocketsServer.h>

#include <memory>
#include <string>
#include <vector>

#include "util/ScreenshotUtil.h"

// Structure to hold file information
struct FileInfo {
  String name;
  size_t size;
  bool isEpub;
  bool isDirectory;
};

class CrossPointWebServer {
 public:
  struct WsUploadStatus {
    bool inProgress = false;
    size_t received = 0;
    size_t total = 0;
    std::string filename;
    std::string lastCompleteName;
    size_t lastCompleteSize = 0;
    unsigned long lastCompleteAt = 0;
  };

  // Used by POST upload handler
  struct UploadState {
    HalFile file;
    String fileName;
    String path = "/";
    size_t size = 0;
    bool success = false;
    String error = "";

    // Upload write buffer - batches small writes into larger SD card operations
    // 4KB is a good balance: large enough to reduce syscall overhead, small enough
    // to keep individual write times short and avoid watchdog issues
    static constexpr size_t UPLOAD_BUFFER_SIZE = 4096;  // 4KB buffer
    std::vector<uint8_t> buffer;
    size_t bufferPos = 0;

    UploadState() { buffer.resize(UPLOAD_BUFFER_SIZE); }
  } upload;

  CrossPointWebServer();
  ~CrossPointWebServer();

  // Start the web server (call after WiFi is connected)
  void begin();

  // Stop the web server
  void stop();

  // Call this periodically to handle client requests
  void handleClient();

  // Check if server is running
  bool isRunning() const { return running; }

  WsUploadStatus getWsUploadStatus() const;

  // Get the port number
  uint16_t getPort() const { return port; }

  // [WEB 低堆重启 2026-09-01] 开关"堆闸门低堆静默重启"。
  //   true : 堆闸门拦下大页面时, 发完 503 兜底页后触发 silentRestartToPhoneTransfer()
  //          (软重启整理堆 -> 跳过开机动画 -> 直达 Phone Transfer 页)。
  //   false: 保持原行为(只发 503 兜底页, 不重启)。默认 false;
  //          由 PhoneTransferActivity::startWebServer() 置 true, 其它所有者(CrossPointWebServerActivity)不动。
  void setLowHeapRestartEnabled(bool enabled) { lowHeapRestartEnabled_ = enabled; }
  bool isLowHeapRestartEnabled() const { return lowHeapRestartEnabled_; }

 private:
  std::unique_ptr<WebServer> server = nullptr;
  std::unique_ptr<WebSocketsServer> wsServer = nullptr;
  bool running = false;
  bool watchdogTaskRegistered = false;
  bool apMode = false;  // true when running in AP mode, false for STA mode
  uint16_t port = 80;
  uint16_t wsPort = 81;  // WebSocket port
  NetworkUDP udp;
  bool udpActive = false;
  bool lowHeapRestartEnabled_ = false;  // 堆闸门低堆静默重启开关(仅 PhoneTransferActivity 打开)

  // WebSocket upload state
  void onWebSocketEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length);
  static void wsEventCallback(uint8_t num, WStype_t type, uint8_t* payload, size_t length);
  void abortWsUpload(const char* tag);

  // File scanning
  void scanFiles(const char* path, const std::function<void(FileInfo)>& callback, bool* stopFlag = nullptr) const;
  String formatFileSize(size_t bytes) const;
  bool isEpubFile(const String& filename) const;

  // Request handlers
  void handleRoot() const;
  void handleJszip() const;
  void handleNotFound() const;
  void handleStatus() const;
  void handleFileList() const;
  void handleFileListData() const;
  // FileManager 拆分的静态资源(见 handleFileList 路由注释)
  void handleFilesCss() const;
  void handleFilesAppJs(const char* data, size_t len) const;
  void handleDownload() const;
  void handleUpload(UploadState& state) const;
  void handleUploadPost(UploadState& state) const;
  void handleCreateFolder() const;
  void handleRename() const;
  void handleMove() const;
  void handleDelete() const;

  // Settings handlers
  void handleSettingsPage() const;
  void handleGetSettings() const;
  void handlePostSettings();

  // Font management handlers
  void handleFontsPage() const;
  void handleFontList() const;
  void handleFontUpload();
  void handleFontUploadData();
  void handleFontDelete();

  // Font upload state
  // [2026-09-14 abort 修复] buffer 改【懒分配】: 原构造函数 eager resize(4096), 在长会话堆耗尽时
  //   4KB 分配也会 bad_alloc → 构造函数外抛 → std::terminate → 整机 abort(实测: 打开
  //   PhoneTransfer 起服务即崩, backtrace: FontUploadState::FontUploadState → vector::resize
  //   → operator new → __cxa_throw → terminate)。字体上传是低频功能, 没理由在服务器构造时
  //   就占着 4KB; 改为 handleFontUploadData 的 UPLOAD_FILE_START 处按需 ensureBuffer()。
  struct FontUploadState {
    HalFile file;
    std::string familyName;
    std::string filePath;
    bool valid = false;
    bool magicChecked = false;
    size_t bytesWritten = 0;
    static constexpr size_t BUFFER_SIZE = 4096;
    std::vector<uint8_t> buffer;
    size_t bufferPos = 0;

    FontUploadState() = default;  // 不再 eager 分配(见上)

    // 【作用】按需分配上传缓冲(仅字体上传真正开始时调用一次)。
    // 【入参】无。【返回值】bool —— true=缓冲就绪(已有或本次分配成功);
    //   false=堆不足分配失败(调用方应拒绝本次上传, 返回错误页, 而不是 abort 整机)。
    bool ensureBuffer() {
      if (buffer.size() == BUFFER_SIZE) return true;  // 已就绪(幂等)
      if (ESP.getFreeHeap() < BUFFER_SIZE + 8 * 1024) return false;  // 留 8KB 余量, 不足不硬来
      buffer.resize(BUFFER_SIZE);  // 预检过了这里基本不会抛; 即使抛, 上传处理器是独立调用点
      return buffer.size() == BUFFER_SIZE;
    }
  } fontUpload;

  // OPDS server handlers
  void handleGetOpdsServers() const;
  void handlePostOpdsServer();
  void handleDeleteOpdsServer();

  // Wi-Fi credential handlers
  void handleGetWifiNetworks() const;
  void handlePostWifiNetwork();
  void handleDeleteWifiNetwork();

  // Live screenshot: stream the current framebuffer as a BMP over HTTP
  void handleSnapshot();

  // Reverse-control command endpoint: POST /api/cmd with JSON {"cmd":"...","arg":"..."}
  // (or form fields cmd=/arg=). Drives the device's ActivityManager from the PC.
  void handleApiCmd();
};
