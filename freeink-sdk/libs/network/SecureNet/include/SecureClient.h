#pragma once

// FreeInk SDK — TLS 1.3 secure client.
//
// WHY: the precompiled mbedTLS shipped in the ESP-IDF/pioarduino package has
// TLS 1.3 compiled out as empty stubs (PSA crypto prerequisites disabled), so
// WiFiClientSecure / esp_http_client cannot reach TLS-1.3-only servers
// (e.g. KOSync at kosync.ak-team.com:3042 — handshake fails with
// -0x7780 MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE). A -D Kconfig flag can't change a
// precompiled .a, and a custom_sdkconfig rebuild fails on managed-component
// dependencies. The only fix that doesn't rebuild ESP-IDF is to bring our own
// TLS stack compiled from source: wolfSSL, which supports TLS 1.3 + PSA.
//
// SecureClient is an Arduino Client wrapping a wolfSSL session over a plain
// WiFiClient transport, independent of system mbedTLS.
//
// OPT-IN: enable with -DFREEINK_NET_WOLFSSL=1 and add wolfSSL to lib_deps. With
// the flag off, this compiles to an inert no-op (connectSecure() returns false)
// so the rest of the SDK builds without the wolfSSL dependency present.

#include <Arduino.h>
#include <Client.h>
#include <WiFiClient.h>

struct WOLFSSL;  // 前向声明(全局): 仅 wolfSSL I/O 回调签名使用, 不引入完整 wolfSSL 头(保持 _ssl 不透明)

namespace freeink {

class SecureClient : public Client {
 public:
  SecureClient() = default;
  ~SecureClient() override;

  // Certificate / verification configuration (applied before connect()).
  void setCACert(const char* rootCA);
  void setInsecure();  // skip peer verification (testing only)

  // Connect and perform a TLS 1.3 handshake to host:port (uses the SNI host).
  int connect(IPAddress ip, uint16_t port) override;
  int connect(const char* host, uint16_t port) override;

  size_t write(uint8_t b) override;
  size_t write(const uint8_t* buf, size_t size) override;
  int available() override;
  int read() override;
  int read(uint8_t* buf, size_t size) override;
  int peek() override;
  void flush() override;
  void stop() override;
  uint8_t connected() override;
  operator bool() override { return connected(); }

  // True if the library was built with wolfSSL TLS 1.3 support enabled.
  static bool tls13Available();

 private:
  int connectWithMethod(const char* host, uint16_t port, void* method, const char* label);

  // wolfSSL I/O 回调(静态成员): 实现见 SecureClient.cpp 的 wcSend/wcRecv。
  //   注册于 connectWithMethod(wolfSSL_SetIOSend/Recv), I/O 上下文(ctx)设为 this。
  static int wcSend(WOLFSSL* ssl, char* buf, int sz, void* ctx);
  static int wcRecv(WOLFSSL* ssl, char* buf, int sz, void* ctx);

  // [修复①] 写停滞快速失败阈值: 连续这么多次"连接还在但 write 失败"即判定死连接。
  //   本设备(e39p1)实测死连接 write 约每 ~900ms 卡一次(对端消失但 lwIP 尚未察觉,
  //   connected() 仍 true), 原映射 WANT_WRITE 使 wolfSSL 空转 12s+ 才超时。阈值取 8 ->
  //   死连接约 7s 内快速失败(CONN_CLOSE), 远快于原 12s+; 同时容忍至多 7 次良性背压
  //   (健康链路的 WANT_WRITE 在 wolfSSL 内部重试中立即恢复, 不会累积到阈值)。
  static constexpr int kSendStallLimit = 8;
  int _sendStallCount = 0;  // 当前连续写停滞次数(写成功即清零, stop() 重置)

  WiFiClient _transport;
  const char* _rootCA = nullptr;
  bool _insecure = false;
  void* _ssl = nullptr;  // WOLFSSL* (opaque to keep wolfSSL headers out of here)
  void* _ctx = nullptr;  // WOLFSSL_CTX*
  bool _connected = false;
};

#if defined(FREEINK_NET_WOLFSSL)
// [2026-08-25 TLS 握手竞技场] 安装握手专用内存竞技场(接管 wolfSSL 全部分配, 复用同一块、不碰全局堆)。
// 惰性安装: 首次 TLS 建连时也会自动安装, 故 main.cpp 通常无需调用; 保留为可选入口。
// 注: 不借出 52KB 帧缓冲 —— 那是一套无先例、易引发 NULL 帧缓冲崩溃的 hack, 已撤回。
//     本竞技场靠"放大到能吞下整个握手(记录缓冲+兜底)"来避免兜底溢出全局堆, 是正经的 wolfSSL 自定义分配器用法。
void initTlsArena();
#endif

}  // namespace freeink
