#include "HttpDownloader.h"

#include <Arduino.h>
#include <Logging.h>
#include <Memory.h>
#include <SDCardManager.h>  // [2026-09-08] sdTotalBytes()/sdUsedBytes(): 写短时打出 SD 剩余空间, 区分"卡满"与"I/O 错误"
#include <base64.h>
#include <cstdlib>
#include <cstdio>     // snprintf: 把字节数格式化为 "xx.x KB"/"xx.x MB" 字符串(下载日志用)
#include <cstring>    // strrchr: 取日志文件名(去掉目录, 规避 256B 日志行截断)
#include <esp_heap_caps.h>
#include <WiFi.h>  // WiFi.status()/localIP(): 下载前网络门闩(断网则放弃重试, 不空转)
#include "SilentRestart.h"  // silentRestart(): 网络访问低堆兜底(静默重启回主页整理堆碎片, 跳过开机动画)

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#if defined(FREEINK_NET_WOLFSSL)
#include <SecureHttpClient.h>
#else
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#endif

namespace {
#if !defined(FREEINK_NET_WOLFSSL)
// RX holds the response headers. Smaller buffers leave enough contiguous heap
// for mbedTLS on redirect-heavy OPDS feeds while still preserving the headers
// we read directly (Location, Content-Length).
constexpr int HTTP_RX_BUF = 2048;
constexpr int HTTP_TX_BUF = 512;
#endif
// Per-socket-op timeout. Some OPDS download endpoints are slow to send headers
// (>15s) and chunked catalogs stall mid-body, so 15s killed them. 60s gives
// slow servers room. esp_http_client's timeout_ms is uint32, so unlike Arduino
// HTTPClient's uint16 setTimeout it doesn't silently truncate.
constexpr int HTTP_TIMEOUT_MS = 60000;
constexpr size_t READ_CHUNK = 1024;
constexpr int MAX_REDIRECTS = 5;

// 低堆门闩(供 downloadToFileResume 握手前检查): SecureClient.cpp 当前【禁用】TLS 沙箱(g_poolInit 恒 false,
//   tlsArenaOnConnectStart 不调 poolInit), 故 wolfSSL 全部分配直落全局堆——握手【确实】消耗全局 largest 连续块。
//   门闩只在"余量舒适"时放行握手:
//   kMinHeapFreeForTls    — 全局堆总余量(覆盖 CTX/SSL 结构体 + 收发缓冲 + SD 写入缓冲);
//   kMinHeapLargestForTls — 最大连续块: 仅在 contiguous 足够容纳【单条 record 缓冲】时才尝试握手,
//     避免注定失败的握手空转反复 malloc 把堆打成碎片, 进而拖累后续段/下载(-112 死亡螺旋)。
//   [2026-11-21] 随 patch_wolfssl.py RECORD_SIZE 8192->12288 同步抬升: 每条 record 缓冲现在是 12KB 连续块,
//     free 门闩 18KB->30KB(2×12KB 缓冲 + CTX/SSL ~6KB ≈ 36KB 全占用, 30KB 是"值得尝试"的下限),
//     largest 门闩 5KB->12KB(必须放得下单条 12KB record 缓冲, <12KB 时握手必失败)。
//     注意 largest 门闩同时被 maybeSilentRestartOnLowHeap 用作静默重启阈值(见下), 抬升后
//     "largest 在 5-12KB 的碎片态"从"勉强能握手(旧 8KB record)"变为"直接重启回收堆"——这是
//     RECORD_SIZE 放大的必然代价, 属预期行为。回滚: 与 kChunk/RECORD_SIZE 一起回滚(见 kChunk 处注释)。
constexpr size_t kMinHeapFreeForTls = 30 * 1024;
constexpr size_t kMinHeapLargestForTls = 12 * 1024;

// 堆诊断快照: 打印全局堆 free / 最大连续块 largest / 历史最小 free(minFreeEver 反映峰值碎片)。
//   排查"下载 -112 / largest 越访问越低"时用: 一眼看出是总量不足, 还是被缓存连接/响应体钉住导致连续块塌缩。
static void logHeap(const char* tag) {
  const size_t freeNow = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  const size_t minEver = heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT);
  LOG_INF("HEAP", "[%s] free=%uKB largest=%uKB minFreeEver=%uKB", tag, (unsigned)(freeNow / 1024),
          (unsigned)(largest / 1024), (unsigned)(minEver / 1024));
}

// 【作用】把字节数格式化为人类可读字符串, 供下载日志显示"已下载/总大小"。
// 【入参】bytes = 待格式化的字节数(0 也合法, 输出 "0.0KB"); out = 输出缓冲(调用方保证 ≥32 字节)。
// 【返回值】无, 结果写入 out。
// 【规则】<1MB 用 KB(保留 1 位小数), ≥1MB 用 MB(保留 1 位小数)。本项目 build 已启用 printf 浮点支持
//   (参考 FontDownloadActivity 的 "%.1f MB"), 故可安全使用 %f。
static void formatSize(size_t bytes, char* out) {
  if (bytes >= 1024u * 1024u) {
    // 作用: 超过 1MB -> 以 MB 为单位, 大文件进度一眼可读。
    snprintf(out, 32, "%.1fMB", static_cast<double>(bytes) / (1024.0 * 1024.0));
  } else {
    // 作用: 不足 1MB -> 以 KB 为单位。
    snprintf(out, 32, "%.1fKB", static_cast<double>(bytes) / 1024.0);
  }
}

// [网络兜底 2026-09-12] 网络访问低堆兜底: 进入任意网络操作前检查最大连续空闲块(largest)。
//   当 largest 已低于 TLS 握手所需下限(kMinHeapLargestForTls=12KB, 对齐 RECORD_SIZE=12288)时, 继续走下载/请求只会让
//   wolfSSL 握手反复失败(取不到连续记录缓冲)并进一步打散堆(下载 -112 死亡螺旋)。
//   此时不再返回失败交给上层重试, 而是直接 silentRestart() —— 软重启(ESP.restart())并借
//   RTC_NOINIT 标志让 setup() 跳过开机动画、直达主页(不显示 BootActivity), 把 DRAM 恢复到
//   开机时的干净状态。下次用户重新发起下载时堆已整理好, 握手可成功。
//   阈值复用文件顶部 kMinHeapLargestForTls(与现有 TLS 门闩同一来源), 单一真相、不引入魔数。
//   说明: silentRestart() 在 deepSleepInProgress 时会提前返回(不重启); 此函数随后也让调用方
//   正常继续(通常会在后续分配/握手失败处优雅退出), 不造成额外副作用。
static void maybeSilentRestartOnLowHeap(const char* tag) {
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (largest < kMinHeapLargestForTls) {
    LOG_ERR("HTTP", "[%s] largest free DRAM %uKB < %uKB: silent restart to recover heap", tag,
            (unsigned)(largest / 1024), (unsigned)(kMinHeapLargestForTls / 1024));
    silentRestart();  // 静默重启回主页(跳过开机动画), 不返回
  }
}

struct Sink {
  std::function<bool(const uint8_t*, size_t)> write;  // returns false to abort the transfer
  HttpDownloader::ProgressCallback progress;
  bool* cancelFlag = nullptr;
  size_t total = 0;
  size_t downloaded = 0;
  size_t rangeStart = 0;       // if > 0, a "Range: bytes=rangeStart-" header is sent (resume)
  size_t rangeEnd = 0;         // if > 0, the Range header is bounded "bytes=start-end" (bounded CHUNK download)
  bool rangeRequested = false;  // set true once we actually emitted the Range header
  // [2026-09-28 新增] 本段(body)期望接收的字节数(有界 Range 的段长 / 整包重下的文件总大小)。
  //   透传给 SecureHttpClient::setExpectedBodyLength: 当服务器响应无 Content-Length(走 readUntilClose
  //   靠连接关闭判定结束)时, 收到即停, 不再因 keep-alive 不下发 close 而空等 60s(进度 100% 却下不完)。
  size_t expectedChunkLen = 0;
  // [2026-09-08 新增] 请求"不要对响应体做内容编码(gzip/br)"。
  //   仅由【文件下载】路径置位(downloadToFileResume); fetchUrl(API/JSON) 保持 false,
  //   因为 JSON 体积小且 gzip 收益明显, 且 fetchUrl 字符串版要按 Content-Length 一次性 reserve,
  //   变大只会增加 OOM 风险。详见 runGetWolf / runGet 中该标志的使用处注释。
  bool identityEncoding = false;
  int status = 0;               // HTTP status code of the (final) response
};

bool isRedirect(int status) {
  return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

// Parse the total size out of a Content-Range header, e.g. "bytes 100-999/1000"
// -> 1000. Returns -1 if unparseable (missing header, wrong unit, malformed).
long parseContentRangeTotal(const char* hdr) {
  if (!hdr) return -1;
  const std::string s(hdr);
  if (s.rfind("bytes", 0) != 0) return -1;  // must start with "bytes"
  const size_t slash = s.find('/');
  if (slash == std::string::npos) return -1;
  return std::strtol(s.c_str() + slash + 1, nullptr, 10);
}

#if defined(FREEINK_NET_WOLFSSL)
// persistent: 调用方持有的长连接。传入非空则复用已有 TLS 会话(keep-alive)，省去每次 Range 续传都重新握手；
// 仅在跨主机重定向或传输失败时才由本函数置空，让调用方下一轮重建。这是大文件(无 PSRAM 板)续传提速的关键：
// 否则每段都要一次完整 TLS 握手(ECC 堆尖峰)，1.3MB 书约 90 段 = 90 次握手，极慢且易失败("经常下不下来")。
HttpDownloader::DownloadError runGetWolf(const std::string& startUrl, const std::string& username,
                                         const std::string& password, Sink& sink,
                                         std::unique_ptr<freeink::SecureHttpClient>& persistent,
                                         size_t expectedChunkLen = 0) {
  std::string url = startUrl;

  // [2026-10-31 上层有限次重连重试] 仅针对"传输层失败"做有界重试：死连接被修复①快速失败后、
  //   或某段 GET 在建连/握手后尚未写入任何 body 即失败(堆不足等)时，丢旧连接、用全新连接重来最多
  //   kConnRetries 次。重试安全前提 = 本段尚未向 sink 写入任何字节(sink.downloaded == dlAtEntry)，
  //   否则重发同 Range 会把 body 写到错误偏移、损坏落盘文件/JSON；中途断连(body 已部分写入)一律不重试，
  //   交外层 resume / 用户重发 CMD 处理(那里按 have+downloaded 正确续传)。业务错误(4xx/5xx/abort/
  //   file-error/重定向耗尽)绝不重试。
  static constexpr int kConnRetries = 2;  // 额外重连次数；单段(含 fetchUrl)总尝试 = 1 + 2 = 3
  for (int connTry = 0; connTry <= kConnRetries; ++connTry) {
    bool retryTransport = false;             // 本次是否因传输层失败需要外层重连重试
    const size_t dlAtEntry = sink.downloaded;  // 本层重连入口时已收字节(累计)：作为"是否安全重试"的判据
    for (int hop = 0; hop <= MAX_REDIRECTS; ++hop) {
    // 复用或新建：首次 / 上次失效时建新 client；否则复用上一段的 keep-alive 连接(跳过握手)。
    const bool reused = (persistent != nullptr);
    if (!persistent) persistent = std::make_unique<freeink::SecureHttpClient>();
    freeink::SecureHttpClient& http = *persistent;
    http.setTimeout(HTTP_TIMEOUT_MS);
    http.setInsecure();
    // [2026-09-28] 把本段期望字节数透传给 client: 服务器无 Content-Length 时 body 收满即停,
    //   不再因 keep-alive 不下发 close 而空等 60s(进度 100% 却下不完的根因)。
    http.setExpectedBodyLength(expectedChunkLen);
    if (!http.begin(url)) {
      LOG_ERR("HTTP", "wolfSSL bad URL: %s", url.c_str());
      persistent.reset();
      return HttpDownloader::HTTP_ERROR;
    }
    // setUserAgent replaces SecureHttpClient's built-in UA; addHeader would
    // append a second User-Agent header, which strict servers reject (aiohttp
    // answers 400 "Duplicate 'User-Agent' header found").
    http.setUserAgent("CrossPoint-ESP32-" CROSSPOINT_VERSION);
    if (!username.empty() && !password.empty()) {
      const std::string credentials = username + ":" + password;
      const String encoded = base64::encode(credentials.c_str());
      http.addHeader("Authorization", std::string("Basic ") + encoded.c_str());
    }
    // Resume: ask the server to send only the bytes we don't have yet.
    // 有界 CHUNK 续传: rangeEnd>0 时发 "bytes=start-end"(每段只拉一小段, 让服务器把响应装进较小的
    // TLS record/分片, 降低单段内存峰值、规避大记录在某些 TLS 栈下的截断/断开; 对 mbedTLS/wolfSSL  alike)。
    if (sink.rangeStart > 0 || sink.rangeEnd > 0) {
      std::string range = "bytes=" + std::to_string(sink.rangeStart) + "-";
      if (sink.rangeEnd > 0) range += std::to_string(sink.rangeEnd);
      http.addHeader("Range", range);
      sink.rangeRequested = true;
    }
    // [2026-09-08 新增] 文件下载显式声明 Accept-Encoding: identity。
    // 【作用】告诉源站/CDN: 不要对响应体套 gzip/br, 直接给我原始字节流。
    // 【为什么需要】ai-reader.com.cn(Cloudflare) 对图片 URL 的响应头是
    //   `vary: Accept-Encoding` 且【不带 Content-Length】—— 走 chunked / readUntilClose。
    //   本工程下载链路【没有任何 Content-Encoding 解压环节】(全仓检索确认: 下载路径不处理 gzip),
    //   于是产生两个后果:
    //     ① 无法判断"下没下完" —— readUntilClose 只能靠【连接关闭】判定完成,
    //        中途被掐断时与"正常结束"无法区分(实测 33.7s 断连 -> wolfSSL incomplete 失败)。
    //     ② 一旦源站对 .txt 等可压缩类型套了 gzip, 落盘的就是 gzip 二进制 -> 打开是乱码。
    //   声明 identity 后, 源站在不压缩时通常能给出 Content-Length, body 改走 readFixed,
    //   有明确长度即可判定完成; 同时彻底排除 ② 的乱码风险。
    // 【代价】epub/mobi/pdf/png/jpg 本身已是 deflate/zip 压缩, gzip 对它们几乎零收益 -> 无额外流量;
    //   仅 .txt 理论可变大, 但本客户端从不发送 Accept-Encoding(全仓检索确认), 源站本就不会压缩它,
    //   故实际流量不变。
    // 【范围】仅文件下载置位(见 Sink::identityEncoding), API/JSON 的 fetchUrl 不受影响。
    if (sink.identityEncoding) http.addHeader("Accept-Encoding", "identity");

    const size_t heapFreePre = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    const size_t heapLargestPre = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    LOG_DBG("HTTP", "wolfSSL GET (reuse=%d, free=%uKB largest=%uKB): %s", (int)reused,
            (unsigned)(heapFreePre / 1024), (unsigned)(heapLargestPre / 1024), url.c_str());
    const int status = http.GET(
        [&http, &sink](const uint8_t* data, size_t len) {
          const int st = http.getStatus();
          if (st != 200 && st != 206) return true;  // only stream body on 200/206
          if (sink.total == 0) {
            if (st == 206) {
              // 206: derive the real total from Content-Range (Content-Length is
              // just the remaining chunk).
              const std::string cr = http.getHeader("Content-Range");
              const long t = parseContentRangeTotal(cr.c_str());
              if (t > 0) sink.total = static_cast<size_t>(t);
            } else if (http.hasContentLength()) {
              sink.total = http.getContentLength();
            }
          }
          if (!sink.write(data, len)) return false;
          sink.downloaded += len;
          if (sink.progress && sink.total > 0) sink.progress(sink.downloaded, sink.total);
          return true;
        },
        [&sink]() { return sink.cancelFlag && *sink.cancelFlag; },
        expectedChunkLen);

    sink.status = status;  // captured for the caller (e.g. to detect Range-ignored 200)
    {
      const size_t heapFreePost = heap_caps_get_free_size(MALLOC_CAP_8BIT);
      const size_t heapLargestPost = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
      LOG_DBG("HTTP", "wolfSSL GET done status=%d freeDelta=%dKB largestDelta=%dKB (now free=%uKB largest=%uKB)",
              status, (int)((int64_t)heapFreePost - (int64_t)heapFreePre) / 1024,
              (int)((int64_t)heapLargestPost - (int64_t)heapLargestPre) / 1024, (unsigned)(heapFreePost / 1024),
              (unsigned)(heapLargestPost / 1024));
    }
    if (http.aborted()) { persistent.reset(); return HttpDownloader::ABORTED; }
    if (status < 0) {
      LOG_ERR("HTTP", "wolfSSL request failed (connTry %d/%d): %s", connTry + 1, kConnRetries + 1, url.c_str());
      persistent.reset();   // 传输失败：弃旧连接，下一轮重建
      // 仅当本段尚未写入任何 body 才安全重试(同 Range 重发不会错位)；否则直接失败交外层 resume。
      if (connTry < kConnRetries && sink.downloaded == dlAtEntry) { retryTransport = true; break; }
      return HttpDownloader::HTTP_ERROR;
    }
    if (isRedirect(status)) {
      const std::string location = http.getHeader("location");
      if (location.empty() || !freeink::SecureHttpClient::resolveUrl(url, location, url)) {
        LOG_ERR("HTTP", "wolfSSL bad redirect: %d", status);
        persistent.reset();
        return HttpDownloader::HTTP_ERROR;
      }
      persistent.reset();   // 跨主机重定向：旧连接不可复用
      continue;
    }
    if (status != 200 && status != 206) {
      LOG_ERR("HTTP", "wolfSSL unexpected status: %d", status);
      persistent.reset();
      return HttpDownloader::HTTP_ERROR;
    }
    if (http.callbackAborted()) { persistent.reset(); return HttpDownloader::FILE_ERROR; }
    if (!http.responseComplete()) {
      LOG_ERR("HTTP", "wolfSSL incomplete (connTry %d/%d): got %zu of %zu bytes", connTry + 1, kConnRetries + 1,
              sink.downloaded, sink.total);
      persistent.reset();   // 中途断连：socket 已损坏，弃之重建
      // 仅当本段尚未写入任何 body 才安全重试；中途断连(body 部分写入)不重试，交外层 resume 续传。
      if (connTry < kConnRetries && sink.downloaded == dlAtEntry) { retryTransport = true; break; }
      return HttpDownloader::HTTP_ERROR;
    }
    return HttpDownloader::OK;
    }
    if (retryTransport) continue;   // 跳到外层 connTry++ 重连重试(丢旧连接、用新连接重来)
    persistent.reset();
    LOG_ERR("HTTP", "too many redirects");
    return HttpDownloader::HTTP_ERROR;
  }
  // 理论不可达(重定向耗尽已在上方 return)；兜底。
  persistent.reset();
  return HttpDownloader::HTTP_ERROR;
}
#endif

#if !defined(FREEINK_NET_WOLFSSL)
// Streams a GET body through sink.write in READ_CHUNK pieces. Uses the manual
// open/fetch_headers/read path rather than esp_http_client_perform(): perform()
// pushes the whole body through an event callback and reports a chunked body
// that ends early as ESP_ERR_HTTP_INCOMPLETE_DATA, whereas the read loop streams
// large/slow files and surfaces a short read directly.
HttpDownloader::DownloadError runGet(const std::string& url, const std::string& username, const std::string& password,
                                     Sink& sink) {
  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.buffer_size = HTTP_RX_BUF;
  config.buffer_size_tx = HTTP_TX_BUF;
  config.timeout_ms = HTTP_TIMEOUT_MS;
  // Verify HTTPS against the bundled CA roots. This build has esp-tls
  // CONFIG_ESP_TLS_INSECURE off, so an unverified TLS handshake can't be set
  // up at all; the model is public servers over verified https and local
  // servers over plain http (esp_http_client picks the transport from the URL
  // scheme, so http:// needs no cert config). The prior setInsecure() worked
  // only because Arduino's ssl_client drives mbedtls directly.
  config.crt_bundle_attach = esp_crt_bundle_attach;
  config.keep_alive_enable = true;

  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) {
    LOG_ERR("HTTP", "client init failed");
    return HttpDownloader::HTTP_ERROR;
  }

  // esp_http_client_set_header(client, "User-Agent", "CrossPoint-ESP32-" CROSSPOINT_VERSION);
  if (!username.empty() && !password.empty()) {
    // Preemptive Basic auth, like the prior addHeader; don't wait for a 401.
    const std::string credentials = username + ":" + password;
    const String header = "Basic " + base64::encode(credentials.c_str());
    esp_http_client_set_header(client, "Authorization", header.c_str());
  }
  // Resume: ask for the bytes we don't have yet.
  // 有界 CHUNK 续传: rangeEnd>0 时发 "bytes=start-end"(同 runGetWolf 说明)
  if (sink.rangeStart > 0 || sink.rangeEnd > 0) {
    std::string rangeHdr = "bytes=" + std::to_string(sink.rangeStart) + "-";
    if (sink.rangeEnd > 0) rangeHdr += std::to_string(sink.rangeEnd);
    esp_http_client_set_header(client, "Range", rangeHdr.c_str());
    sink.rangeRequested = true;
  }
  // 与 runGetWolf 同款: 文件下载声明 identity, 争取 Content-Length + 避免 gzip 落盘乱码。
  // (仅 Sink::identityEncoding 置位时生效, API/JSON 的 fetchUrl 不受影响。)
  if (sink.identityEncoding) esp_http_client_set_header(client, "Accept-Encoding", "identity");

  // open()/read() does not auto-follow redirects (only perform() does), so step
  // 30x responses manually. OPDS download endpoints and the GitHub release CDN
  // both redirect.
  esp_err_t err = esp_http_client_open(client, 0);
  if (err != ESP_OK) {
    LOG_ERR("HTTP", "open failed: %s", esp_err_to_name(err));
    esp_http_client_cleanup(client);
    return HttpDownloader::HTTP_ERROR;
  }
  int64_t contentLength = esp_http_client_fetch_headers(client);
  int status = esp_http_client_get_status_code(client);
  sink.status = status;
  for (int hop = 0; isRedirect(status) && hop < MAX_REDIRECTS; ++hop) {
    if (esp_http_client_set_redirection(client) != ESP_OK) break;
    esp_http_client_close(client);
    err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
      LOG_ERR("HTTP", "redirect open failed: %s", esp_err_to_name(err));
      esp_http_client_cleanup(client);
      return HttpDownloader::HTTP_ERROR;
    }
    contentLength = esp_http_client_fetch_headers(client);
    status = esp_http_client_get_status_code(client);
    sink.status = status;
  }

  if (status != 200 && status != 206) {
    LOG_ERR("HTTP", "unexpected status: %d", status);
    esp_http_client_cleanup(client);
    return HttpDownloader::HTTP_ERROR;
  }

  // 206 carries the *remaining* length in Content-Length; derive the real total
  // from Content-Range. For 200 we use Content-Length directly.
  if (status == 206) {
    const char* cr = esp_http_client_get_header(client, "Content-Range");
    const long t = parseContentRangeTotal(cr);
    if (t > 0) sink.total = static_cast<size_t>(t);
  } else {
    sink.total = contentLength > 0 ? static_cast<size_t>(contentLength) : 0;
  }

  auto buf = makeUniqueNoThrow<char[]>(READ_CHUNK);
  if (!buf) {
    LOG_ERR("HTTP", "OOM: %u byte read buffer", (unsigned)READ_CHUNK);
    esp_http_client_cleanup(client);
    return HttpDownloader::HTTP_ERROR;
  }

  while (true) {
    if (sink.cancelFlag && *sink.cancelFlag) {
      esp_http_client_cleanup(client);
      return HttpDownloader::ABORTED;
    }
    const int read = esp_http_client_read(client, buf.get(), READ_CHUNK);
    if (read < 0) {
      LOG_ERR("HTTP", "read error after %zu bytes", sink.downloaded);
      esp_http_client_cleanup(client);
      return HttpDownloader::HTTP_ERROR;
    }
    if (read == 0) break;  // all data received
    if (!sink.write(reinterpret_cast<const uint8_t*>(buf.get()), read)) {
      esp_http_client_cleanup(client);
      return HttpDownloader::FILE_ERROR;
    }
    sink.downloaded += read;
    if (sink.progress && sink.total > 0) sink.progress(sink.downloaded, sink.total);
  }

  const bool complete = esp_http_client_is_complete_data_received(client);
  esp_http_client_cleanup(client);
  if (!complete) {
    LOG_ERR("HTTP", "incomplete: got %zu of %zu bytes", sink.downloaded, sink.total);
    return HttpDownloader::HTTP_ERROR;
  }
  return HttpDownloader::OK;
}
#endif  // !FREEINK_NET_WOLFSSL

// All HTTP(S) fetches go through wolfSSL when it is the active TLS stack: it
// speaks TLS 1.3 and reads large bodies from servers where the esp_http_client/
// mbedTLS path fails to connect or stalls mid-stream. Plain-http URLs still use a
// WiFiClient inside runGetWolf, so this is safe for non-TLS targets too.
HttpDownloader::DownloadError runGetSecure(const std::string& url, const std::string& username,
                                           const std::string& password, Sink& sink,
                                           size_t expectedChunkLen = 0) {
#if defined(FREEINK_NET_WOLFSSL)
  std::unique_ptr<freeink::SecureHttpClient> tmp;  // 一次性连接，用完即弃（保持 fetchUrl/downloadToFile 旧行为）
  return runGetWolf(url, username, password, sink, tmp, expectedChunkLen);
#else
  // 非 wolfSSL 构建走 esp_http_client: 其自身按 Content-Length/chunked 判定结束, 此处 expectedChunkLen 仅作
  // 防御性上限透传(当前未使用), 不改变行为。
  (void)expectedChunkLen;
  return runGet(url, username, password, sink);
#endif
}

// —— 跨 fetchUrl 调用的 keep-alive 长连接缓存（仅 wolfSSL 构建启用）——
// 作用: 同一 host 的多次 API 调用(如 ReaderApi 连 read.ai-calendar.cn 的 getBookDetail/setTaskFinish/...)
//       复用同一条 TLS 通道，跳过每次 15s 的 TCP+TLS 建连(跨境 HK 服务器丢 SYN 时单次建连极慢)。
//       只有"该 host 首次"付建连代价，之后秒级。这是 API 访问"一直很慢"的客户侧主修复。
// 线程安全: g_connCacheMtx 串行化对缓存 map 的访问；取出的连接在调用期间已移出 map，
//           故不会有两线程同时持有同一条连接。非 wolfSSL 构建不编译本段(走 runGet 一次性连接)。
#if defined(FREEINK_NET_WOLFSSL)
static std::mutex g_connCacheMtx;
static std::map<std::string, std::unique_ptr<freeink::SecureHttpClient>> g_connCache;
constexpr size_t kMaxCachedConns = 6;  // 防止不同 host 无限占用 socket：超量时整体清空重建

// 从 URL 提取 host 桶键(authority，含端口)：用于缓存分桶。解析失败返回空串 → 不走缓存。
static std::string hostKeyOf(const std::string& url) {
  const size_t sp = url.find("://");
  if (sp == std::string::npos) return "";
  const size_t hostStart = sp + 3;
  const size_t slash = url.find('/', hostStart);
  const std::string authority = (slash == std::string::npos) ? url.substr(hostStart)
                                                            : url.substr(hostStart, slash - hostStart);
  return authority;
}

// 取/建一个到 url 所属 host 的连接：命中缓存且未被占用则取出复用；否则返回 nullptr(调用方新建)。
static std::unique_ptr<freeink::SecureHttpClient> cacheTake(const std::string& url) {
  const std::string key = hostKeyOf(url);
  if (key.empty()) return nullptr;
  std::lock_guard<std::mutex> lk(g_connCacheMtx);
  auto it = g_connCache.find(key);
  if (it != g_connCache.end()) {
    auto client = std::move(it->second);
    g_connCache.erase(it);  // 取出期间该 host 槽位空出；并发同 host 调用会新建临时连接，安全
    LOG_DBG("HTTP", "cacheTake HIT host=%s (reuse, cachedConns now=%u)", key.c_str(), (unsigned)g_connCache.size());
    return client;
  }
  LOG_DBG("HTTP", "cacheTake MISS host=%s (fresh handshake)", key.c_str());
  return nullptr;
}

// 用完后放回缓存(仅成功且连接仍可用时)；失败(连接可能已损坏，runGetWolf 已置空)传 nullptr → 直接丢弃。
static void cacheReturn(const std::string& url, std::unique_ptr<freeink::SecureHttpClient> client) {
  if (!client) return;
  const std::string key = hostKeyOf(url);
  if (key.empty()) return;
  std::lock_guard<std::mutex> lk(g_connCacheMtx);
  if (g_connCache.size() >= kMaxCachedConns) {
    LOG_INF("HTTP", "cache full (%u>=%u): clearing all cached connections to reclaim DRAM", (unsigned)g_connCache.size(),
            (unsigned)kMaxCachedConns);
    g_connCache.clear();  // 超量：清空重建，避免 socket 泄漏
  }
  g_connCache[key] = std::move(client);
  LOG_DBG("HTTP", "cacheReturn host=%s (cachedConns=%u)", key.c_str(), (unsigned)g_connCache.size());
}
#endif
}  // namespace

// 【作用】关闭并释放所有缓存的 keep-alive HTTPS 连接(回收 wolfSSL 上下文占用的 ~16~32KB/条 DRAM)。
//   g_connCache / g_connCacheMtx 在上面的匿名命名空间 + #if FREEINK_NET_WOLFSSL 内; 同一翻译单元
//   的成员函数可直接访问(匿名命名空间仅限内部链接, 不限同文件可见性)。非 wolfSSL 构建无缓存, 空操作。
void HttpDownloader::closeCachedConnections() {
#if defined(FREEINK_NET_WOLFSSL)
  size_t n = 0;
  {
    std::lock_guard<std::mutex> lk(g_connCacheMtx);
    n = g_connCache.size();
    g_connCache.clear();  // unique_ptr 析构 -> SecureHttpClient 关闭 wolfSSL/transport, 释放其 DRAM
  }
  if (n) LOG_INF("HTTP", "closed %zu cached keep-alive connection(s)", n);
#endif
}

void HttpDownloader::logHeapStatus(const char* tag) { logHeap(tag); }

bool HttpDownloader::fetchUrl(const std::string& url, Stream& outContent, const std::string& username,
                              const std::string& password, bool useCache) {
  // LOG_DBG("HTTP", "Fetching: %s", url.c_str());
  // [网络兜底 2026-09-12] 进入网络请求即查 largest: 已碎片化则静默重启回主页恢复堆态。
  maybeSilentRestartOnLowHeap("fetchUrl:stream");
  Sink sink;
  sink.write = [&outContent](const uint8_t* data, size_t len) { return outContent.write(data, len) == len; };
#if defined(FREEINK_NET_WOLFSSL)
  // 复用跨调用缓存的 keep-alive 连接：同 host 仅首次付建连代价，之后秒级。
  std::unique_ptr<freeink::SecureHttpClient> client;
  if (useCache) client = cacheTake(url);
  if (!client) client = std::make_unique<freeink::SecureHttpClient>();
  const HttpDownloader::DownloadError result = runGetWolf(url, username, password, sink, client);
  if (useCache) cacheReturn(url, (result == OK) ? std::move(client) : nullptr);
  return result == OK;
#else
  return runGetSecure(url, username, password, sink) == OK;
#endif
}

bool HttpDownloader::fetchUrl(const std::string& url, std::string& outContent, const std::string& username,
                              const std::string& password, bool useCache) {
  // LOG_DBG("HTTP", "Fetching: %s", url.c_str());
  outContent.clear();  // start clean; the sink appends, so don't carry prior content
  // [网络兜底 2026-09-12] 进入网络请求即查 largest: 已碎片化则静默重启回主页恢复堆态。
  maybeSilentRestartOnLowHeap("fetchUrl:string");
  Sink sink;

  // This firmware is built with -fno-exceptions, so std::string growth that can't
  // allocate calls std::terminate() -> abort() (no try/catch can catch it). The
  // original OOM crash came from append() doubling/reallocating the body buffer in
  // the tight, fragmented DRAM window right after the TLS handshake. Mitigation:
  // as soon as we learn Content-Length, reserve the whole body once (single
  // allocation, no mid-download doubling) and gate it behind a contiguous-DRAM
  // free check so a body that can't fit returns false gracefully instead of
  // terminating the device. (This board is "No PSRAM" -> 320 KB DRAM only.)
  bool reserved = false;
  sink.write = [&outContent, &sink, &reserved](const uint8_t* data, size_t len) {
    if (!reserved && sink.total > 0) {
      const size_t need = sink.total + 128;  // body + slack for other live allocs
      const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
      if (largest < need) {
        LOG_ERR("HTTP", "OOM risk: largest free DRAM %u < needed %u; aborting transfer",
                (unsigned)largest, (unsigned)need);
        return false;  // graceful: sink.write=false stops the download, no reboot
      }
      outContent.reserve(sink.total);
      reserved = true;
    }
    outContent.append(reinterpret_cast<const char*>(data), len);
    return true;
  };
#if defined(FREEINK_NET_WOLFSSL)
  // 复用跨调用缓存的 keep-alive 连接：同 host 仅首次付建连代价，之后秒级。
  std::unique_ptr<freeink::SecureHttpClient> client;
  if (useCache) client = cacheTake(url);
  if (!client) client = std::make_unique<freeink::SecureHttpClient>();
  const HttpDownloader::DownloadError result = runGetWolf(url, username, password, sink, client);
  if (useCache) cacheReturn(url, (result == OK) ? std::move(client) : nullptr);
  return result == OK;
#else
  return runGetSecure(url, username, password, sink) == OK;
#endif
}

bool HttpDownloader::fetchUrl(const std::string& url, const DataCallback& onData, const std::string& username,
                              const std::string& password, bool useCache) {
  // LOG_DBG("HTTP", "Fetching: %s", url.c_str());
  // [网络兜底 2026-09-12] 进入网络请求即查 largest: 已碎片化则静默重启回主页恢复堆态。
  maybeSilentRestartOnLowHeap("fetchUrl:data");
  Sink sink;
  sink.write = onData;
#if defined(FREEINK_NET_WOLFSSL)
  // 复用跨调用缓存的 keep-alive 连接：同 host 仅首次付建连代价，之后秒级。
  std::unique_ptr<freeink::SecureHttpClient> client;
  if (useCache) client = cacheTake(url);
  if (!client) client = std::make_unique<freeink::SecureHttpClient>();
  const HttpDownloader::DownloadError result = runGetWolf(url, username, password, sink, client);
  if (useCache) cacheReturn(url, (result == OK) ? std::move(client) : nullptr);
  return result == OK;
#else
  return runGetSecure(url, username, password, sink) == OK;
#endif
}

// 【作用】确保 destPath 的父目录存在，并与"打开文件"同一线程（worker pthread）执行。
//        根因（e39p1 实测下载 result=2 / Failed to open file for writing）：
//        SDMMC/FsVolume 后端下，vol().mkdir() 只把新目录项**暂存进 RAM 缓存**，并不自动落盘；
//        若无显式 flush，后续 open() 读到的仍是盘上旧拷贝 → 看不到刚建的父目录 → 打开失败。
//        修复关键：每创建一级目录就【打开并立即关闭】它一次——FsFile::close() 会 sync，
//        把该目录项(位于其父目录扇区)写进卡，open() 才能看到。同时防御"上次失败残留的文件
//        占着同名路径"导致 mkdir 建不出目录。
// 【入参】destPath — 目标文件路径（如 /cloud/118/My Life - Volume 1.txt）。
// 【返回值】bool — 父目录是否就绪（exists 为真）。
static bool ensureParentDir(const std::string& destPath) {
  const size_t ls = destPath.find_last_of('/');
  if (ls == std::string::npos) return true;  // 无父目录（根），open 一定能建文件
  const std::string parent = destPath.substr(0, ls);

  // 打开并立即关闭目录：FsFile::close() 会 sync，把该目录项(位于其父目录扇区)落盘。
  auto flushDir = [](const std::string& d) {
    HalFile f = Storage.open(d.c_str(), O_RDONLY);
    f.close();
  };
  // 确保某一级：若残留的是"文件"而非"目录"，先删掉再建；已存在目录则跳过。
  auto ensureSeg = [&](const std::string& seg) {
    HalFile f = Storage.open(seg.c_str(), O_RDONLY);
    if (f && !f.isDirectory()) {
      LOG_DBG("HTTP", "ensureParentDir: stale file at [%s], removing", seg.c_str());
      f.close();
      Storage.remove(seg.c_str());
    } else {
      f.close();
    }
    if (!Storage.exists(seg.c_str())) {
      const bool ok = Storage.mkdir(seg.c_str());
      LOG_DBG("HTTP", "ensureParentDir: mkdir [%s] -> %d", seg.c_str(), (int)ok);
      flushDir(seg);  // 关键：把刚建的目录项落盘
    }
  };

  for (size_t i = 1; i < parent.size(); ++i) {
    if (parent[i] == '/') ensureSeg(parent.substr(0, i));
  }
  ensureSeg(parent);
  const bool ready = Storage.exists(parent.c_str());
  LOG_DBG("HTTP", "ensureParentDir: parent [%s] ready=%d", parent.c_str(), (int)ready);
  return ready;
}

HttpDownloader::DownloadError HttpDownloader::downloadToFile(const std::string& url, const std::string& destPath,
                                                             ProgressCallback progress, bool* cancelFlag,
                                                             const std::string& username, const std::string& password) {
  LOG_DBG("HTTP", "Downloading: %s -> %s", url.c_str(), destPath.c_str());

  // [网络兜底 2026-09-12] 进入下载即查 largest: 已碎片化则静默重启回主页恢复堆态(不显示 BootActivity)。
  maybeSilentRestartOnLowHeap("downloadToFile");

  if (Storage.exists(destPath.c_str())) {
    Storage.remove(destPath.c_str());
  }
  ensureParentDir(destPath);  // 与下面的 open 同线程，规避 SdFat 跨任务目录缓存不一致
  HalFile file;
  if (!Storage.openFileForWrite("HTTP", destPath.c_str(), file)) {
    LOG_ERR("HTTP", "Failed to open file for writing");
    return FILE_ERROR;
  }

  Sink sink;
  sink.progress = std::move(progress);
  sink.cancelFlag = cancelFlag;
  sink.identityEncoding = true;  // 文件下载: 见 Sink::identityEncoding 注释(争取 Content-Length + 防 gzip 落盘)
  sink.write = [&file](const uint8_t* data, size_t len) { return file.write(data, len) == len; };

  const DownloadError result = runGetSecure(url, username, password, sink);
  // Close before any remove() on the same path; DESTRUCTOR_CLOSES_FILE would
  // otherwise close only after the remove.
  file.close();

  if (result != OK) {
    Storage.remove(destPath.c_str());
    return result;
  }
  if (sink.downloaded == 0) {
    LOG_ERR("HTTP", "no data received");
    Storage.remove(destPath.c_str());
    return HTTP_ERROR;
  }
  LOG_DBG("HTTP", "Downloaded %zu bytes", sink.downloaded);
  return OK;
}

HttpDownloader::DownloadError HttpDownloader::downloadToFileResume(
    const std::string& url, const std::string& destPath, ProgressCallback progress, bool* cancelFlag,
    const std::string& username, const std::string& password, size_t expectedTotal) {
  LOG_DBG("HTTP", "Resumable download: %s -> %s", url.c_str(), destPath.c_str());

  // [网络兜底 2026-09-12] 进入续传即查 largest: 已碎片化则静默重启回主页恢复堆态(不显示 BootActivity)。
  maybeSilentRestartOnLowHeap("downloadToFileResume");

  // 确保父目录存在（与下面的 open 同线程，规避 SdFat 跨任务目录缓存不一致导致 open 失败）。
  ensureParentDir(destPath);

  // 大文件（如 gutenberg 1.2MB）经 TLS 常因服务器/CDN 中途断连、no-PSRAM 板堆抖动、
  // 或 UI 刷新抢占 socket（墨水屏每次 404ms 刷新）而只收到部分字节就 EOF。这里用「Range 续传」：
  // 整文件只建一条 persistent 连接(只握一次手), 内层 CHUNK 循环在同一连接上逐段发 Range 把文件拉完
  // (实测 gutenberg 单次连接约传 ~14KB 即被服务器断开, 1.3MB 文件约需 90+ 段续传; 段间是同一连接的
  // 续传而非重连重试)。[2026-08-27] 去掉外层重连重试: 连接断开/握手失败即返回 HTTP_ERROR,
  // 由上层标 ERROR 让用户择时 Retry, 不再自动重连(避免反复握手把全局堆打成碎片 -> 下载 -112 死亡螺旋)。
  // [2026-08-27] 去掉下载失败重试逻辑: 整文件走一条 persistent 连接(内层 CHUNK 循环已覆盖全部续传段,
  //   只握一次手), 连接断开/握手失败即返回 HTTP_ERROR, 由上层标 ERROR 让用户择时 Retry, 不再自动重连重试。
  constexpr int kMaxAttempts = 1;
  DownloadError result = OK;
  logHeap("dl:enter");  // 进入下载: 打印初始堆态(含 g_connCache 是否已在上一项 setTaskFinish 后驻留)
  // [2026-09-28] 记录本次 downloadToFileResume 进入时刻(ms), 供下方每 chunk 日志输出"已下载耗时(分钟)"。
  //   用 millis()(Arduino 核心, 自 boot 起 ms 计数); 同一文件多次重入(UI 重开)各算各的会话耗时。
  const uint32_t dlStartMs = millis();
  // [2026-09-29 修复] 看门狗改为双保险, 不再用"按文件大小估算的 5 分钟总时长上限"(那会把跨太平洋慢链路
  //   ~10KB/s 的健康下载误杀, 见榴莲月饼.jpg 实测 5.4MB 需 ~9 分钟被 300000ms 上限误中断):
  //   ① kStallMs —— 连续无任何字节到达即判卡死(真挂起兜底, 如 readUntilClose 等连接关闭/Content-Length 失真);
  //      单段 GET 自身已有 60s 读超时, 此处 2 分钟无进度再放弃作为双保险。
  //   ② kMaxDownloadMs —— 30 分钟绝对上限, 任何极端情况都不让 worker 永久挂起(正常值远早于上限结束)。
  const uint32_t kStallMs = 120000u;        // 2 分钟无任何字节到达 -> 判定卡死并放弃
  const uint32_t kMaxDownloadMs = 1800000u; // 30 分钟绝对上限(兜底, 非性能阈值)
#if defined(FREEINK_NET_WOLFSSL)
  std::unique_ptr<freeink::SecureHttpClient> persistent;  // 跨续传段复用的长连接：省去每段一次 TLS 握手(无 PSRAM 板续传提速关键)
#endif
  for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
    if (cancelFlag && *cancelFlag) {
      result = ABORTED;
      break;
    }
    //   网络掉线时(localIP=0.0.0.0 / status!=WL_CONNECTED), 本次下载必 DNS -54 / Host unreachable
    //   全失败, 纯属空转刷屏且拖住 WS 重连(本设备网络由 NET 监控自动重连)。单次尝试下直接放弃本次下载,
    //   待网络恢复后由用户重发 CMD:IMG 重新触发。
    if (WiFi.status() != WL_CONNECTED || WiFi.localIP() == IPAddress(0, 0, 0, 0)) {
      LOG_ERR("HTTP", "network down (WiFi.status=%d); aborting download at attempt %d",
               (int)WiFi.status(), attempt);
      result = HTTP_ERROR;
      break;
    }
    // 低堆短路: [2026-08-27 校准] TLS 后端是 wolfSSL(platformio.ini 定义 -DFREEINK_NET_WOLFSSL=1)。
    //   【重要·与旧注释不同】SecureClient.cpp 当前【禁用】TLS 沙箱(g_poolInit 恒 false,
    //   tlsArenaOnConnectStart 不调 poolInit), 故 wolfSSL 全部分配直落全局堆——握手【确实】消耗全局
    //   largest 连续块。旧注释里"已重定向到 28KB .bss 静态池、握手不碰全局堆"已过时, 以 SecureClient.cpp 为准。
    //   因此本门闩对握手成败仍有意义: largest 连续块不足时, 即便 free 总量够, 握手也会因取不到连续记录缓冲而失败。
    //   阈值(见文件顶部 kMinHeap*): free<30KB 或 largest<12KB 即 abort。largest 抬到 12KB 的目的——
    //   仅在 contiguous≥12KB(RECORD_SIZE=12288 的单条 record 缓冲)时才尝试握手, 避免 sub-12KB 时"注定失败"的握手空转反复 malloc 把堆
    //   打成碎片, 进而拖累后续段/下载(-112 死亡螺旋)。
    const size_t heapFree = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    const size_t heapLargest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    // [网络兜底 2026-09-12] largest 连续块不足 -> 静默重启回主页恢复开机堆态(不再 abort 重试陷入 -112 死亡螺旋)。
    //   阈值复用文件顶部 kMinHeapLargestForTls(12KB, 对齐 RECORD_SIZE=12288), 与入口 maybeSilentRestartOnLowHeap 同一来源。
    if (heapLargest < kMinHeapLargestForTls) {
      LOG_ERR("HTTP", "heap too fragmented (largest=%uKB < %uKB); silent restart to recover",
              (unsigned)(heapLargest / 1024), (unsigned)(kMinHeapLargestForTls / 1024));
      silentRestart();  // 软重启 + RTC_NOINIT 标志 -> setup() 跳过开机动画直达主页(不显示 BootActivity)
      break;            // 正常不可达(silentRestart 内 ESP.restart 不返回); 仅 deepSleepInProgress 提前返回时走失败路径
    }
    if (heapFree < kMinHeapFreeForTls) {
      LOG_ERR("HTTP", "heap too low for TLS (free=%uKB < %uKB); aborting download at attempt %d",
              (unsigned)(heapFree / 1024), (unsigned)(kMinHeapFreeForTls / 1024), attempt);
      result = HTTP_ERROR;
      break;
    }
    logHeap("dl:beforeAttempt");  // 每次 attempt 前堆态: 看 largest 是否够握手的舒适余量
    // 每轮重新统计磁盘已有字节（上一轮可能又写了一段），据此决定是续传(have>0)还是整包(have==0)。
    size_t have = 0;
    {
      HalFile sz;
      if (Storage.openFileForRead("HTTP", destPath.c_str(), sz)) {
        have = sz.fileSize();
        sz.close();
      }
    }

    // [2026-09-28 方案A] 已完整文件零重下短路: 若上游提供了可信 total(expectedTotal>0) 且磁盘已落盘
    //   字节 == 该 total, 文件必定完整(与下方 Edit-1 完成判定同口径: 盘上字节==真实大小即判完成),
    //   直接返回 OK 并【不发任何 Range 】——彻底消除"已完整文件重开下载界面 -> 发越界 Range -> OSS 回 200
    //   整包 append -> heal 删 -> 整包重下"那一整圈浪费(用户实测: 6.32MB 已完整文件重开仍被整包重下传一次)。
    //   expectedTotal<=0(上游未提供 size, 如 SystemUpdateActivity 固件更新)时本短路不触发, 行为与改动前一致。
    //   have>expectedTotal(盘上过大)不在此处理, 留给下方既有 Edit-1 修复判定(发一次试探 Range 学 total 后 heal)。
    if (expectedTotal > 0 && have == expectedTotal) {
      LOG_INF("HTTP", "have %zu == expectedTotal %zu: file already complete, skip re-download",
              have, expectedTotal);
      result = OK;
      break;  // 跳出 attempt 循环 -> 末尾 size 校验(非空)通过 -> 返回 OK(零网络传输)
    }
    // 每轮重新打开文件：have>0 续传(不截断、seek 到末尾)；have==0 整包(截断旧内容)。
    // 这样避免跨轮复用可能被 remove 过的陈旧句柄。
    const oflag_t oflag = (have > 0) ? (O_WRITE | O_CREAT) : (O_WRITE | O_CREAT | O_TRUNC);
    HalFile file = Storage.open(destPath.c_str(), oflag);
    if (!file) {
      // 兜底：极少数情况下刚 mkdir 的目录在 open 时仍未可见（SdFat 目录缓存时序），
      // 重 mkdir + 重试一次 open，基本可消除这种偶发失败。
      ensureParentDir(destPath);
      file = Storage.open(destPath.c_str(), oflag);
    }
    if (!file) {
      // 诊断：打印父目录真实状态，定位到底是 mkdir 没建出来还是 open 本身失败。
      const std::string parent = destPath.substr(0, destPath.find_last_of('/'));
      HalFile pd = Storage.open(parent.c_str(), O_RDONLY);
      LOG_ERR("HTTP", "open failed. parent=[%s] exists=%d isDir=%d", parent.c_str(),
              (int)Storage.exists(parent.c_str()), (int)(pd && pd.isDirectory()));
      pd.close();
      LOG_ERR("HTTP", "Failed to open file for writing: %s", destPath.c_str());
      result = FILE_ERROR;
      break;
    }
    if (have > 0 && !file.seek(have)) {
      LOG_ERR("HTTP", "resume seek %zu failed for %s", have, destPath.c_str());
      file.close();
      result = FILE_ERROR;
      break;
    }

    // 进度回调：把"本会话已落盘字节(have) + 本次连接已收字节(downloaded)"作为【累计】进度上报。
    // 关键点：runGetSecure 内部的 Sink.downloaded 每次重试都会从 0 重新计数，若直接把 downloaded
    // 给上层，进度条会每次重试都从 ~2% 跳回原点（永不上涨的假象）。这里叠加 have 才是真正的累计值。
    Sink sink;
    sink.progress = [progress, have](size_t downloaded, size_t total) {
      if (progress) progress(have + downloaded, total);
    };
    sink.cancelFlag = cancelFlag;
    sink.rangeStart = have;  // 起始偏移(续传则 >0)
    // 文件下载: 声明 identity 编码, 争取拿到 Content-Length 并避免源站 gzip 导致落盘乱码。
    // 详见 Sink::identityEncoding 与 runGetWolf 中的同名注释。API/JSON 的 fetchUrl 不置此位。
    sink.identityEncoding = true;
    // [2026-09-08] 写短(部分写)时打 ERR: 此前该失败点完全静默, 上层只看到 result=2(FILE_ERROR)
    //   却无任何线索区分"网络断"还是"SD 写失败"。write 返回值 != len 即 SdFat 写 I/O 失败
    //   (卡满/卡繁忙超时/SPI 错误/掉卡), 这里留痕后由回调链置 callbackAborted。
    //   [2026-09-08 补] 同时打 getWriteError() 标志(SdFat WRITE_ERROR)与 SD 剩余空间
    //   (sdTotalBytes-sdUsedBytes, 20s 缓存) —— free 接近 0 = 卡满, 否则多为 I/O/超时类错误。
    sink.write = [&file, &destPath](const uint8_t* data, size_t len) {
      const size_t written = file.write(data, len);
      if (written != len) {
        const bool werr = file.getWriteError();
        const uint64_t totalB = SdMan.sdTotalBytes();
        const uint64_t usedB = SdMan.sdUsedBytes();
        LOG_ERR("HTTP", "SD write short: %zu of %zu bytes -> %s (writeError=%d, sdFree=%lluKB of %lluMB)",
                written, len, destPath.c_str(), (int)werr,
                (unsigned long long)((totalB >= usedB) ? (totalB - usedB) / 1024 : 0),
                (unsigned long long)(totalB / (1024 * 1024)));
      }
      return written == len;
    };

    // 【2026-08-25 有界 CHUNK 续传】根因(原 wolfSSL 版): patch_wolfssl.py 把 wolfSSL 输入缓冲钉成
    //   RECORD_SIZE + STATIC_CHUNKS_ONLY, 收不下服务器(nginx)发来的 >RECORD_SIZE 的 TLS record
    //   (gutenberg 等大文件被切成 ~16KB record) -> 读致命错 -> 连接死 -> 重握手(-112)。
    //   小段请求让服务器把这段响应装进较小的 TLS record/分片 -> 单段内存峰值低、不易截断断开。
    //   同一 persistent 连接内循环拉多段直到整文件完成, 故整文件【只握一次手】,
    //   既不掉线也不反复握手。仅当某段传输失败(连接真死)才 break 出内层, 由外层 attempt 循环重握手续传。
    //   依赖: 服务器对小响应用小块 record(nginx 默认如此); gutenberg 实测支持 206 续传。
    // [2026-11-21 吞吐优化·中档] kChunk 7168 -> 11264: patch_wolfssl.py RECORD_SIZE 同步 8192 -> 12288,
    //   每段 body 从 ~7KB 提到 ~11KB, 分段请求数减 ~1/3(每段固定开销 ≈ 一个 RTT + 头解析 + 206 处理)。
    //   两值必须【成对】改: kChunk 必须 <= RECORD_SIZE - ~1KB 余量, 否则 nginx 会发出 >RECORD_SIZE 的
    //   单条 record -> wolfSSL 输入缓冲装不下 -> -112 致命错。代价: 每条 TLS 连接临时内存
    //   24+12=~36KB(原 16+8=~24KB); 若下载期堆水位 < ~36KB 出现握手失败(-342), 回滚方案 =
    //   本值改回 7168 + patch_wolfssl.py 改回 8192(见该文件 MEMFIX-IMG 注释)。
    constexpr size_t kChunk = 11264;  // 11KB body, 留余量避免超 RECORD_SIZE=12288
    bool fileComplete = false;
    bool restartFromScratch = false;
    // [2026-09-29 修复] 无进度看门狗跟踪变量: 记录【上一次内层循环】结束时已接收字节数与对应时刻。
    //   每轮内层循环开头比较 sink.downloaded 与上值: 若有增长=下载健康(只是慢), 刷新时刻;
    //   若连续 kStallMs(2 分钟) 字节数无任何增长=真卡死(如 TLS 读挂起/连接假活), 放弃本文件。
    //   初始值 = 进入内层循环前的快照, 避免首轮即误触发(首段 GET 尚未返回, downloaded 仍是 0)。
    size_t lastDownloaded = sink.downloaded;          // 上一次循环已接收字节数(累计, 跨段不重置)
    uint32_t lastProgressMs = dlStartMs;              // 上一次收到字节的时刻(ms)
    while (!fileComplete && !restartFromScratch) {
      // [2026-09-29 修复] 改为"无进度看门狗": 仅当【连续一段时间没有任何字节到达】才放弃(真卡死兜底),
      //   绝不因"下载慢"而误杀(跨太平洋 OSS ~10KB/s, 5.4MB 需 ~9 分钟, 属健康下载)。单段 GET 的 60s 读超时
      //   已能处理绝大多数挂起; 此处 2 分钟无进度再放弃作为双保险。另设 30 分钟绝对上限防极端情况。
      if (sink.downloaded > lastDownloaded) {
        lastDownloaded = sink.downloaded;
        lastProgressMs = millis();
      } else if (millis() - lastProgressMs > kStallMs) {
        LOG_ERR("HTTP", "download stall watchdog: no progress for %ums (have=%zu, total=%zu), aborting",
                (unsigned)kStallMs, have + sink.downloaded, sink.total);
        result = HTTP_ERROR;
        break;
      }
      if (millis() - dlStartMs > kMaxDownloadMs) {
        LOG_ERR("HTTP", "download watchdog: exceeded %ums (have=%zu, total=%zu), aborting",
                (unsigned)kMaxDownloadMs, have + sink.downloaded, sink.total);
        result = HTTP_ERROR;
        break;
      }
      sink.rangeStart = have + sink.downloaded;       // 当前已落盘偏移(跨段累计)
      // [2026-09-29 修复] Range 请求头的 end 必须夹到文件尾(sink.total-1), 否则末段会请求【越界 Range】
      //   (如 5770240-5777407 而文件仅 5773759, 多要 648 字节)。阿里云 OSS 等服务器【不夹紧越界 Range】,
      //   直接回 200 整包(实测 111.tmp 末段 status=200) -> 触发 status==200 的 restartFromScratch(删文件整包重下)
      //   -> 重下需全新 TLS 握手(reuse=0), 而此时设备堆已见底(minFree=1.5KB) -> wolfSSL_connect failed(-342) -> 下载失败。
      //   现象表现为"进度 5.5MB/5.5MB 已满却判 download failed"。夹 end 后末段变合法 in-bounds 206, 正常收尾, 不再误判。
      //   注: sink.total 来自上一段 206 的 Content-Range 总大小, 本段请求前已确知; 首段 total==0 不夹(文件<kChunk 的
      //   边界由 status==200 既有逻辑兜, 不影响绝大多数 >=11KB 文件)。
      sink.rangeEnd = sink.rangeStart + kChunk - 1;
      if (sink.total > 0 && sink.rangeEnd >= sink.total) sink.rangeEnd = sink.total - 1;
      // [2026-09-23 修复] 本段开始前磁盘已落盘字节(含 have)。用于下方 status==200 的"整包是否已从偏移 0 正确写满"
      // 判定, 替代原先的 have——have 是 attempt 起始时统计的一次性快照, 不能反映本循环已写入的段。
      const size_t writtenBefore = sink.rangeStart;
      // [2026-09-28] 本段期望字节数 = 有界段长(段尾超出文件则取剩余)。透传给 SecureHttpClient 作 body 读取上限:
      //   服务器响应无 Content-Length(走 readUntilClose 靠连接关闭判定)时, 收满即停, 不再因 keep-alive 不下发
      //   close 而空等 60s(进度 100% 却下不完的根因)。sink.total 首段为 0 -> 取 0(不强制上限, 沿用旧行为)。
      sink.expectedChunkLen = (sink.total > 0 && sink.rangeStart < sink.total)
                                  ? (sink.rangeStart + kChunk <= sink.total ? kChunk : (sink.total - sink.rangeStart))
                                  : 0;
      // 进度可读化: 已下载=本段开始前已在盘字节(rangeStart = have + sink.downloaded);
      // 总大小=服务器 Content-Range 解析出的 sink.total(首段尚未收到响应时为 0 -> 显示 "?")。
      // formatSize 按 <1MB 用 KB / ≥1MB 用 MB 格式化(见上方 static 函数)。
      char dlSizeBuf[32], totalSizeBuf[32], elapsedBuf[16], speedBuf[24];
      formatSize(sink.rangeStart, dlSizeBuf);
      if (sink.total > 0) formatSize(sink.total, totalSizeBuf);
      else snprintf(totalSizeBuf, sizeof(totalSizeBuf), "?");
      // [2026-09-28] 已下载耗时(自本次下载会话进入起算, 单位分钟, 一位小数):
      //   用 millis() 差值, 纯整数运算拼 "X.Y min" 避免 printf 浮点依赖(newlib 默认不支持 %f)。
      const uint32_t elapsedMs = millis() - dlStartMs;
      snprintf(elapsedBuf, sizeof(elapsedBuf), "%u.%u min",
               elapsedMs / 60000, (elapsedMs % 60000) / 6000);
      // [2026-10-10] 下载速度(自本次下载会话起算的整体平均速率): 字节数(rangeStart = 已落盘累计) / 耗时秒。
      //   与 formatSize 同源(本工程 newlib 支持 %f, 见 formatSize:71/74), 直接用 %.1f 输出 KB/s 或 MB/s;
      //   耗时不足 1s 或尚未落盘任何字节时无法估速, 显示 ?。
      if (elapsedMs >= 1000 && sink.rangeStart > 0) {
        const double secs = static_cast<double>(elapsedMs) / 1000.0;
        const double bps = static_cast<double>(sink.rangeStart) / secs;
        if (bps >= 1024.0 * 1024.0) snprintf(speedBuf, sizeof(speedBuf), "%.1fMB/s", bps / (1024.0 * 1024.0));
        else snprintf(speedBuf, sizeof(speedBuf), "%.1fKB/s", bps / 1024.0);
      } else {
        snprintf(speedBuf, sizeof(speedBuf), "?");
      }
      // [2026-09-28] 日志行 256 字节硬上限(logPrintf MAX_ENTRY_LEN): 深目录长文件名(如 Harry Potter 全路径 ~135B)
      //   会把整行撑过 256 -> 末尾进度/耗时括号被截断(表现为"进度和时间都不见了")。这里只取文件名(去掉目录),
      //   目录名与文件名本就相同, 诊断够用, 又能给末尾括号留出空间, 让 [进度/总大小, 耗时] 完整显示。
      const char* slash = strrchr(destPath.c_str(), '/');
      const char* shortName = slash ? slash + 1 : destPath.c_str();
      LOG_DBG("HTTP", "download attempt %d chunk: range %zu-%zu -> %s (free=%uKB largest=%uKB persistent=%d) [%s/%s, %s, wall=%s]", attempt,
              sink.rangeStart, sink.rangeEnd, shortName,
              (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024),
              (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024), (int)(persistent != nullptr),
              dlSizeBuf, totalSizeBuf, elapsedBuf, speedBuf);
#if defined(FREEINK_NET_WOLFSSL)
      const bool hadPersistent = (persistent != nullptr);
      result = runGetWolf(url, username, password, sink, persistent, sink.expectedChunkLen);
      if (hadPersistent && persistent == nullptr)
        LOG_DBG("HTTP", "chunk failed: persistent connection dropped by runGetWolf (next attempt rebuilds)");
#else
      result = runGet(url, username, password, sink);
#endif
      // [2026-09-08] 连接中断也要先看 status: 服务器【忽略 Range】时回的是 200 整包(而非 206),
      //   此时本段已把整包字节 append 到 partial 之后 —— 盘上是"旧 partial + 整包"的损坏数据。
      //   原代码在此无条件 break, 永远够不到下面的 status==200 分支, 于是 .tmp 每失败一次就
      //   追加一段整包, 越滚越大(实测 532KB -> 1.8MB -> 3.0MB -> 3.5MB, 续传起点不断越界),
      //   最终表现为"每次下载都失败、文件越下越大却永远下不完"。
      //   处理: 只要 status==200(Range 被忽略), 一律 restartFromScratch —— 删掉当前损坏文件,
      //   再用【不带 Range】的 runGetSecure 整包重下。
      //   注意这里【不能】照搬下方 status==200 的 "writtenBefore==0 -> fileComplete=true": 那条成立的前提是
      //   result==OK(本段完整读完); 而此处是 result!=OK(中途断连), 盘上只有整包的前半截,
      //   标 fileComplete 会把残缺文件当成下完。writtenBefore==0 与 >0 都必须重下。
      if (result != OK) {
        if (sink.status == 200) restartFromScratch = true;
        break;  // 连接断 -> 跳出内层
      }
      // 服务器忽略 Range 回了整包(200):
      //   writtenBefore==0 -> 本段是首个 Range 就直接回整包(从偏移 0 正确写满) -> 标完成;
      //   writtenBefore>0  -> 已写部分字节后服务器突然回整包, 整包被【顺序追加】到 partial 之后
      //                        (如 394240 偏移处再写 400898 字节 -> 795138 = 2× 损坏文件) -> 整包重下。
      //   [2026-09-23 修复] 原判定用 have(attempt 起始快照, 本例恒为 0) 误把"已写 394240 字节后收到整包"
      //   当成"从 0 开始的整包" -> 标完成, 于是落盘 2× 损坏文件(ook.epub 实测 795138 vs 源 400898)。
      if (sink.status == 200) {
        if (writtenBefore == 0) fileComplete = true;
        else restartFromScratch = true;
        break;
      }
      const size_t curHave = have + sink.downloaded;  // 当前磁盘字节(累计)
      if (sink.total > 0 && curHave >= sink.total) { fileComplete = true; break; }
      // 安全网: 未知 total 且已拉超 4 段仍无 Content-Range -> 异常退出交外层
      if (sink.total == 0 && sink.downloaded > kChunk * 4) { result = HTTP_ERROR; break; }
    }
    file.close();  // 每轮关闭，下一轮重新打开（保留盘上内容）
    // 同步 have 到实际磁盘字节(内层 CHUNK 已写入文件), 供下方 0 进展止血判定使用
    {
      HalFile sz;
      if (Storage.openFileForRead("HTTP", destPath.c_str(), sz)) { have = sz.fileSize(); sz.close(); }
    }

    // [2026-09-22 修复] 完成/修复判定(基于本次 attempt 从响应学到的 sink.total):
    //   diskNow == sink.total -> 文件完好, 直接判成功;
    //   diskNow  > sink.total -> 盘上带尾部垃圾(阿里云 OSS 对越界 Range 误回 200 整包 append 所致),
    //                        删后交下方整包重下修复(不再接受"过大文件"当完成, 也不再任其越滚越大);
    //   diskNow  < sink.total -> 确未下完, 不在此判完成(进入 416 兜底或退出重试)。
    {
      if (sink.total > 0) {
        size_t diskNow = 0;
        { HalFile chk; if (Storage.openFileForRead("HTTP", destPath.c_str(), chk)) { diskNow = chk.fileSize(); chk.close(); } }
        if (diskNow == sink.total) {
          LOG_INF("HTTP", "disk %zu == total %zu: download complete", diskNow, sink.total);
          result = OK;
          break;
        }
        if (diskNow > sink.total) {
          LOG_INF("HTTP", "disk %zu > total %zu: removing %zu trailing junk bytes before re-download",
                  diskNow, sink.total, diskNow - sink.total);
          Storage.remove(destPath.c_str());
          have = 0;
          restartFromScratch = true;  // 复用下方整包重下(它内部 remove+O_TRUNC 打开, 这里先删保险)
        }
      }
    }

    if (restartFromScratch) {
      // 触发源: ① 服务器忽略 Range 回 200(整包 append 到 partial 之后, 损坏) ② 上方修复判定发现盘上文件过大(尾部垃圾)。
      // 统一动作: 删掉从零整包重下(原逻辑)。
      LOG_INF("HTTP", "server ignored Range (200) / oversized; restarting from scratch");
      Storage.remove(destPath.c_str());
      have = 0;  // 文件已删: 后续若再进 attempt 必须从 0 开始, 否则会用陈旧 have 造出前置空洞的垃圾文件
      HalFile f2 = Storage.open(destPath.c_str(), O_WRITE | O_CREAT | O_TRUNC);
      if (!f2) {
        result = FILE_ERROR;
        break;
      }
      Sink sink2;
      sink2.progress = progress;
      sink2.cancelFlag = cancelFlag;
      // 本路径正是"服务器忽略 Range"时的整包重下, 最需要 identity: 无 Content-Length 时
      // readUntilClose 只能靠连接关闭判定完成, 中途断连即失败(本次 33.7s 断连的根因场景)。
      sink2.identityEncoding = true;
      // [2026-09-08] 同主循环 sink.write: 写短留 ERR + writeError 标志 + SD 剩余空间, 区分 SD 写失败与网络断连。
      sink2.write = [&f2, &destPath](const uint8_t* data, size_t len) {
        const size_t written = f2.write(data, len);
        if (written != len) {
          const bool werr = f2.getWriteError();
          const uint64_t totalB = SdMan.sdTotalBytes();
          const uint64_t usedB = SdMan.sdUsedBytes();
          LOG_ERR("HTTP", "SD write short (restart): %zu of %zu bytes -> %s (writeError=%d, sdFree=%lluKB of %lluMB)",
                  written, len, destPath.c_str(), (int)werr,
                  (unsigned long long)((totalB >= usedB) ? (totalB - usedB) / 1024 : 0),
                  (unsigned long long)(totalB / (1024 * 1024)));
        }
        return written == len;
      };
      // [2026-09-28] 透传 expectedTotal 作整包上限: 若服务器无 Content-Length, 收满即停, 不再空等 60s。
      const DownloadError r2 = runGetSecure(url, username, password, sink2, (expectedTotal > 0 ? expectedTotal : 0));
      f2.close();
      if (r2 != OK) {
        result = r2;
        continue;  // 整包重下也失败 -> 单次尝试结束, 退出(由上层择时 Retry)
      }
      result = OK;  // [2026-09-22 修复] 整包重下成功: 即便上方内层 attempt 曾因连接断把 result 置为错误,
                    //   此处也必须复位为 OK, 否则函数末尾 `if (result != OK) return result` 会把已修复的文件误报失败。
      break;  // 整包重下成功
    }
    if (fileComplete && result == OK) break;  // 整文件完成(内层判定)
    if (result == ABORTED) break;
    // 其余: result != OK(连接断) 或 安全网退出 -> 单次尝试结束, 返回该错误(无重试); 由上层择时 Retry

    // 完成判定①：本回合已知真实总大小(total 来自 Content-Range)，且磁盘已落盘 == total
    // -> 文件已完整, 判成功。改为精确比对(==)而非 >=: 否则"带尾部垃圾的过大文件"(OSS 越界 200
    // append 所致)会被误判为完成; 过大文件统一由上方修复判定删后整包重下。
    if (sink.total > 0) {
      size_t diskNow = 0;
      { HalFile chk; if (Storage.openFileForRead("HTTP", destPath.c_str(), chk)) { diskNow = chk.fileSize(); chk.close(); } }
      if (diskNow == sink.total) {
        LOG_INF("HTTP", "disk %zu == total %zu: download already complete", diskNow, sink.total);
        result = OK;
        break;
      }
      // diskNow > sink.total 且未触发上方修复(极少见): 不敢擅删, 保留 partial 交上层 Retry。
    }

    // 完成判定②：服务端回 416(Range Not Satisfiable) = 本地 have >= 服务端文件大小，
    // 即磁盘上的文件已经完整。仅当盘上大小与已知 total 吻合(或未知 total 但非空)才判成功，
    // 避免把"过大文件"误判完成(过大文件由上方修复判定删后重下)。
    if (sink.status == 416) {
      size_t diskNow = 0;
      { HalFile chk; if (Storage.openFileForRead("HTTP", destPath.c_str(), chk)) { diskNow = chk.fileSize(); chk.close(); } }
      if (diskNow > 0 && (sink.total == 0 || diskNow == sink.total)) {
        LOG_INF("HTTP", "server returned 416 (local %zu >= remote size): download already complete", diskNow);
        result = OK;
        break;
      }
      // diskNow==0 却收到 416(异常) -> 单次尝试下直接失败退出(循环结束返回 HTTP_ERROR)
    }

  }

  // 全部尝试后仍失败：保留 partial 以便之后从 UI 重试续传。
  if (result != OK) return result;

  // 校验：必须至少收到一些字节，否则视为空文件失败。
  {
    size_t finalSize = 0;
    HalFile chk;
    if (Storage.openFileForRead("HTTP", destPath.c_str(), chk)) {
      finalSize = chk.fileSize();
      chk.close();
    }
    if (finalSize == 0) {
      LOG_ERR("HTTP", "no data received");
      Storage.remove(destPath.c_str());
      return HTTP_ERROR;
    }
  }
  LOG_DBG("HTTP", "Resumable download complete");
  return OK;
}
