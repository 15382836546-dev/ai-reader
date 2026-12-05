#pragma once
#include <HalStorage.h>

#include <functional>
#include <string>

/**
 * HTTP client utility for fetching content and downloading files. Built on
 * esp_http_client: https is verified against the CA bundle, plain http is
 * used for local servers (transport is chosen from the URL scheme).
 */
class HttpDownloader {
 public:
  using ProgressCallback = std::function<void(size_t downloaded, size_t total)>;
  // Called with each body chunk as it arrives; return false to abort. Lets a
  // streaming parser consume the response without buffering the whole body.
  using DataCallback = std::function<bool(const uint8_t* data, size_t len)>;

  enum DownloadError {
    OK = 0,
    HTTP_ERROR,
    FILE_ERROR,
    ABORTED,
  };

  /**
   * Fetch text content from a URL with optional credentials.
   * [2026-08-27] useCache 默认改为 false: 所有 HTTP 调用一律不进 keep-alive 连接缓存
   * (缓存连接常驻 ~13-32KB DRAM, 无 PSRAM 板上挤占 TLS 握手期 largest 连续块, 曾致 -112/-342)。
   * 需要复用时调用方显式传 true。
   */
  static bool fetchUrl(const std::string& url, std::string& outContent, const std::string& username = "",
                       const std::string& password = "", bool useCache = false);

  static bool fetchUrl(const std::string& url, Stream& stream, const std::string& username = "",
                       const std::string& password = "", bool useCache = false);

  /**
   * Stream the response body to onData as it arrives, without buffering it.
   */
  static bool fetchUrl(const std::string& url, const DataCallback& onData, const std::string& username = "",
                       const std::string& password = "", bool useCache = false);

  /**
   * Download a file to the SD card with optional credentials.
   */
  static DownloadError downloadToFile(const std::string& url, const std::string& destPath,
                                      ProgressCallback progress = nullptr, bool* cancelFlag = nullptr,
                                      const std::string& username = "", const std::string& password = "");

  /**
   * Resume-capable file download. If a partial file already exists at destPath,
   * the transfer continues from that byte offset via an HTTP Range request
   * (server must answer 206). If the server ignores Range (200), the partial is
   * discarded and the file is re-downloaded from scratch. On any failure the
   * partial file is PRESERVED so a later call can resume. Returns OK on success,
   * ABORTED if cancelFlag was set, else an error code.
   *
   * [2026-09-28 方案A] expectedTotal: 上游(如 getCloudList 解析出的 CloudFileItem.size)提供的
   *   服务端真实文件字节大小。若 >0 且磁盘已落盘字节 == expectedTotal, 视为已完整并直接返回 OK,
   *   不发任何 Range —— 彻底消除"已完整文件重开下载界面仍被整包重下传一次"的浪费。
   *   传 0(默认, 如 SystemUpdateActivity 固件更新无 size 来源)时此短路不触发, 行为与改动前一致。
   */
  static DownloadError downloadToFileResume(const std::string& url, const std::string& destPath,
                                            ProgressCallback progress = nullptr, bool* cancelFlag = nullptr,
                                            const std::string& username = "", const std::string& password = "",
                                            size_t expectedTotal = 0);

  /**
   * 关闭并释放所有缓存的 keep-alive HTTPS 连接(wolfSSL 上下文, 每条 ~16~32KB DRAM)。
   * 适用场景: 某批 API 调用(如 getCloudList)已彻底完成、短期内不会再请求同一 host 时,
   * 立即回收其缓存的 TLS 连接以腾出 DRAM(例如下载大文件前避免 DRAM 碎片/OOM)。
   * 非 wolfSSL 构建为空操作(无连接缓存)。
   */
  static void closeCachedConnections();

  // 堆诊断：打印全局堆 free / 最大连续块 largest / 历史最小 free，供排查“下载 -112 / largest 越访问越低”。
  //   内部复用 HttpDownloader.cpp 的 logHeap 静态函数。
  static void logHeapStatus(const char* tag);
};
