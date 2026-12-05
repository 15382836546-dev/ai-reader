#include "VoiceTranscriptionApi.h"

// ===========================================================================
// VoiceTranscriptionApi.cpp —— 语音转文字服务端接口实现(HTTP POST + 响应解析)
// ---------------------------------------------------------------------------
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <Arduino.h>               → millis()/delay() 底层声明(本文件暂不用, 保留供重试日志扩展)。
//   <Logging.h>               → LOG_INF/LOG_ERR/LOG_DBG(串口日志宏)。
//   <esp_heap_caps.h>         → heap_caps_get_free_size/largest_free_block(MALLOC_CAP_8BIT,
//                               握手前低堆门闩, 与 HttpDownloader.cpp:44-51 同款)。
//   <SecureHttpClient.h>      → freeink::SecureHttpClient 类(begin/addHeader/POST/getString/
//                                getStatus/end/setInsecure/setTimeout/setUserAgent/setReuse)。
//   <cstdio>                  → snprintf(日志格式化)。
//   <cstring>                 → memchr/strstr(响应解析)。
// ===========================================================================

#include <Arduino.h>
#include <Logging.h>
#include <esp_heap_caps.h>

#include <SecureHttpClient.h>

#include <cstdio>
#include <cstring>  // memchr: JSON 字符串转义扫描时找下一个特殊字符

const char* const VOICE_API_TAG = "VoiceApi";

namespace {
// 与 HttpDownloader.cpp:50-51 同款低堆门闩: largest<8KB 时不发起 HTTPS 握手(否则注定失败且打碎堆)。
constexpr size_t kMinHeapLargestForTls = 8 * 1024;
constexpr uint32_t kHttpTimeoutMs = 30000;  // 单段转写超时(语音段 3 秒, 30s 足够服务端处理)
constexpr const char* kUserAgent = "CrossPoint-ESP32-VoiceTx";
}  // namespace

// 【作用】从 JSON 响应里提取 "text" 字段值, 处理常见 JSON 转义(\" \\ \/ \n \r \t \uXXXX)。
//   非 JSON(纯文本)响应原样返回(去掉首尾空白)。
// 【入参】response —— HTTP 响应体(UTF-8)。
// 【返回值】std::string —— 提取/清理后的文本; 无内容返回空串。
std::string VoiceTranscriptionApi::parseTranscript(const std::string& response) {
  if (response.empty()) return "";

  // 纯文本响应(不是 JSON 对象): 去掉首尾空白直接返回。
  const size_t first = response.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return "";
  if (response[first] != '{') {
    const size_t last = response.find_last_not_of(" \t\r\n");
    return response.substr(first, last - first + 1);
  }

  // JSON: 找 "text" 键(允许键前后有空白, 如 { "text" : "..." })。
  const size_t key = response.find("\"text\"");
  if (key == std::string::npos) return "";
  const size_t colon = response.find(':', key + 6);
  if (colon == std::string::npos) return "";
  const size_t q1 = response.find('"', colon + 1);
  if (q1 == std::string::npos) return "";

  std::string out;
  out.reserve(response.size() - q1 - 1 < 512 ? response.size() - q1 - 1 : 512);
  for (size_t i = q1 + 1; i < response.size(); ++i) {
    const char c = response[i];
    if (c == '"') break;  // 结束引号
    if (c != '\\') {
      out.push_back(c);
      continue;
    }
    // 转义序列: 常见单字符转义直接映射; \uXXXX 取低字节(中文常以 \uXXXX 出现,
    // 但本项目服务端返回 UTF-8 原文, 此处仅作防御性处理)。
    if (++i >= response.size()) break;
    switch (response[i]) {
      case 'n': out.push_back('\n'); break;
      case 'r': out.push_back('\r'); break;
      case 't': out.push_back('\t'); break;
      case 'b': out.push_back('\b'); break;
      case 'f': out.push_back('\f'); break;
      case 'u': {
        // 跳过 4 位十六进制; UTF-8 原文的响应不会走到这里, 只防服务端返回 \u 转义时死循环。
        if (i + 4 < response.size()) i += 4;
        break;
      }
      default: out.push_back(response[i]); break;  // \" \\ \/ 等原样落单字符
    }
  }
  return out;
}

// 【作用】把一段 WAV 上传到转写服务并取回文字 —— 边录边传链路的核心 I/O。
//   【接口替换点 ②】 buildPayload: 当前 application/octet-stream 裸 WAV;
//     若服务端要 multipart(JSON 带 base64 / 分段字段名), 只改这里 + 对应 addHeader。
//   【接口替换点 ③】 parseTranscript: 见该函数实现。
// 【入参】wavPayload —— 完整 WAV 字节(含 44 字节头); 按 const 引用, 内部零拷贝。
// 【返回值】Result —— 见 .h。
VoiceTranscriptionApi::Result VoiceTranscriptionApi::transcribeSegment(const std::string& wavPayload) {
  Result r;
  const size_t len = wavPayload.size();
  if (len == 0) {
    r.error = "empty wav segment";
    return r;
  }

  // 低堆门闩: largest 不足时不握手(避免注定失败的 TLS 尝试把堆打碎, 连累录音落盘)。
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (largest < kMinHeapLargestForTls) {
    r.error = "low heap before TLS handshake";
    LOG_ERR(VOICE_API_TAG, "skip upload: largest=%uKB < %uKB", (unsigned)(largest / 1024),
            (unsigned)(kMinHeapLargestForTls / 1024));
    return r;
  }

  // 作用: 构造 HTTP client(栈上对象; TLS 连接由它持有, end() 析构时关闭)。
  freeink::SecureHttpClient http;
  http.setInsecure();  // 与本项目其它 HTTPS 调用一致(wolfSSL 未接 CA bundle)
  http.setTimeout(kHttpTimeoutMs);
  http.setUserAgent(kUserAgent);
  // 作用: setReuse(false) —— 每段独立连接, 段间释放 TLS 缓冲(约 13-32KB), 避免长连接
  //   与录音 3.2KB 批次缓冲 + WAV 段缓冲争 DRAM; 代价是每段一次握手, 3 秒一段可接受。
  http.setReuse(false);

  if (!http.begin(endpoint())) {
    r.error = "bad endpoint URL";
    LOG_ERR(VOICE_API_TAG, "bad URL: %s", endpoint());
    return r;
  }

  // 【接口替换点 ②】请求头 + 请求体(当前: 裸 WAV 字节流)。
  http.addHeader("Content-Type", "application/octet-stream");
  http.addHeader("Accept", "application/json");

  // 作用: 直接把调用方 move 进来的 wavPayload 交给 POST —— 零额外拷贝(96KB 段在无 PSRAM
  //   板上拷两份=192KB 会挤爆堆)。std::string::data() 在 C++17 起可读。
  const int status = http.POST(wavPayload);
  r.httpStatus = status;
  if (status < 0) {
    r.error = "transport failure";
    LOG_ERR(VOICE_API_TAG, "POST failed (status=%d)", status);
    http.end();
    return r;
  }
  if (status < 200 || status >= 300) {
    char buf[64];
    snprintf(buf, sizeof(buf), "HTTP %d", status);
    r.error = buf;
    LOG_ERR(VOICE_API_TAG, "POST returned %d", status);
    http.end();
    return r;
  }

  // 作用: getString() 取完整响应体(转写文本通常几百字节), parseTranscript 提取文本。
  r.text = parseTranscript(http.getString());
  r.ok = true;
  http.end();
  LOG_INF(VOICE_API_TAG, "segment transcribed: status=%d textLen=%u", status,
          (unsigned)r.text.size());
  return r;
}
