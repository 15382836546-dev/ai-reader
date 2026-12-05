#include "SecureClient.h"
#include <WiFi.h>  // WiFi.localIP()/gatewayIP()/subnetMask()/dnsIP()/hostByName(): HTTPS 建连前诊断本机网络配置

// wolfSSL is only pulled in when explicitly enabled. This keeps the default SDK
// build free of the wolfSSL dependency while leaving a single, well-defined
// integration point for the TLS 1.3 transport.
#if defined(FREEINK_NET_WOLFSSL)
#include <wolfssl/ssl.h>
#include <cstdint>          // uint8_t: wolfSSL I/O 回调与分配器签名用到的定宽整型
#include <esp_heap_caps.h>  // heap_caps_malloc/realloc/MALLOC_CAP_8BIT: 全局堆(动态池借不到时兜底/WS 共存时极少用到)
#include <cstring>          // memcpy: poolRealloc 搬运旧块数据
#include <freertos/FreeRTOS.h>  // portMUX_TYPE/portENTER_CRITICAL/portEXIT_CRITICAL: 跨任务安全锁(深睡后 .bss 清零=未锁态, 可安全复用)

// 作用: wolfSSL 调试日志输出回调。Arduino-wolfSSL 的 logging.c 在 HAVE_WOLFSSL_LOG 下引用此符号,
//       必须由应用提供, 否则链接期 undefined reference(wolfSSL_Arduino_Serial_Print)。仅当
//       wolfSSL_Debugging_ON() 开启时才被调用(默认关闭), 这里打到串口即可。
// 【入参】msg — wolfSSL 内部日志字符串(以 '\n' 结尾)。【返回值】无。
extern "C" int wolfSSL_Arduino_Serial_Print(const char* const msg) {
  if (Serial) Serial.printf("[WOLFSSL] %s", msg);
  return 0;
}
#endif

namespace freeink {

bool SecureClient::tls13Available() {
#if defined(FREEINK_NET_WOLFSSL)
  return true;
#else
  return false;
#endif
}

SecureClient::~SecureClient() {
  stop();
}

void SecureClient::setCACert(const char* rootCA) { _rootCA = rootCA; }
void SecureClient::setInsecure() { _insecure = true; }

#if defined(FREEINK_NET_WOLFSSL)

namespace {
// Only the wolfSSL_get_error() codes. The WOLFSSL_CBIO_ERR_* callback return
// codes never come out of wolfSSL_get_error and collide with fatal wolfCrypt
// errors (MP_MEM is -2 == WOLFSSL_CBIO_ERR_WANT_READ); matching them here made
// an out-of-memory handshake spin until the deadline instead of failing fast.
bool isWantIo(const int err) {
  return err == WOLFSSL_ERROR_WANT_READ || err == WOLFSSL_ERROR_WANT_WRITE;
}
}  // namespace

// 作用: wolfSSL 发送 I/O 回调(静态成员, 注册于 connectWithMethod 的 wolfSSL_SetIOSend)。
//       把底层 WiFiClient 写结果转译为 wolfSSL 回调码, 并消除"死连接空转 12s+"bug。
// 【入参】ssl — wolfSSL 会话(未用); buf/sz — 待发送数据及长度;
//        ctx — SecureClient* (由 wolfSSL_SetIOWriteCtx 设为本对象), 用于访问 _sendStallCount。
// 【返回值】>0 实际发送字节数; WOLFSSL_CBIO_ERR_CONN_CLOSE 连接已死(快速失败);
//          WOLFSSL_CBIO_ERR_WANT_WRITE 暂不可用(稍后重试)。
int SecureClient::wcSend(WOLFSSL* /*ssl*/, char* buf, int sz, void* ctx) {
  auto* self = static_cast<SecureClient*>(ctx);
  const int n = self->_transport.write(reinterpret_cast<const uint8_t*>(buf), sz);
  if (n <= 0) {
    // 对端真正断开: lwIP 已察觉 -> 直接快速失败。
    if (!self->_transport.connected()) {
      self->_sendStallCount = 0;
      return WOLFSSL_CBIO_ERR_CONN_CLOSE;
    }
    // 连接还在但写失败(对端消失但 lwIP 尚未察觉的死连接典型表现): 计一次停滞。
    //   连续超阈值即判定死连接返回 CONN_CLOSE, 让本次 TLS 操作快速失败(原映射 WANT_WRITE
    //   会让 wolfSSL 一直重试直达 12s+ deadline)。写成功分支会清零计数, 故健康链路的
    //   瞬时背压(WANT_WRITE 在 wolfSSL 内部重试中立即恢复)不会累积到阈值。
    if (++self->_sendStallCount > kSendStallLimit) {
      return WOLFSSL_CBIO_ERR_CONN_CLOSE;
    }
    return WOLFSSL_CBIO_ERR_WANT_WRITE;
  }
  self->_sendStallCount = 0;  // 写成功: 清零停滞计数
  return n;
}

// 作用: wolfSSL 接收 I/O 回调(静态成员, 注册于 connectWithMethod 的 wolfSSL_SetIORecv)。
//       把底层 WiFiClient 读结果转译为 wolfSSL 回调码。逻辑同原匿名命名空间实现,
//       仅 ctx 由 WiFiClient* 改为 SecureClient*, 经 self->_transport 访问传输层。
// 【入参】ssl — wolfSSL 会话(未用); buf/sz — 接收缓冲及长度; ctx — SecureClient*。
// 【返回值】>0 实际接收字节数; CONN_CLOSE 对端已断开; WANT_READ 暂无可读数据。
int SecureClient::wcRecv(WOLFSSL* /*ssl*/, char* buf, int sz, void* ctx) {
  auto* self = static_cast<SecureClient*>(ctx);
  if (!self->_transport.connected() && self->_transport.available() == 0)
    return WOLFSSL_CBIO_ERR_CONN_CLOSE;
  if (self->_transport.available() == 0) return WOLFSSL_CBIO_ERR_WANT_READ;
  const int n = self->_transport.read(reinterpret_cast<uint8_t*>(buf), sz);
  if (n <= 0) return WOLFSSL_CBIO_ERR_WANT_READ;
  return n;
}

// [2026-08-27 TLS 分配器·当前状态: 已回退直连全局堆] 本设备 e39p1 DRAM 仅 ~301KB, 任何尺寸的预留沙箱(28KB/16KB)都会
//   在建连借走后把全局 largest 从 ~18KB 压到 ~1.8KB, 导致握手成功后【数据传输阶段】wolfSSL 取不到连续记录缓冲 ->
//   HTTP 请求 60s 超时失败(getDeviceId/小请求也连不上)。故当前【不借池】: tlsArenaOnConnectStart 不再调 poolInit,
//   g_poolInit 恒为 false, 下方 poolMalloc/poolFree/poolRealloc 自动全部回落 heap_caps_malloc/free/realloc
//   (= pre-pool 基线行为, 小请求可正常握手+传输; 大下载的碎片由 HttpDownloader 的低堆短路/分块续传/去重试缓解)。
//   若日后换到有大内存(PSRAM)的设备, 可重新在 tlsArenaOnConnectStart 调 poolInit() 启用沙箱隔离。
//   (下方 poolInit/poolMalloc/poolFree/poolRealloc/poolDeinit/poolOwns 保留为"禁用态"基础设施: 不借池时它们的 fallback 分支
//    等价于 heap_caps 直通; 重新启用只需在 OnConnectStart 调 poolInit。)
constexpr size_t kWolfSslPoolSize = 16 * 1024;                // 16KB TLS 沙箱(动态借全局堆, 不用时常驻, 不抢蓝牙内存)
constexpr size_t kPoolHdrStride = 16;                          // 块头步长(>=sizeof(MemBlk) 且 16 字节对齐: 保证 payload 与下一块头均 16 对齐, 等同 heap_caps 的对齐保证)
static uint8_t* g_wolfSslPoolRaw = nullptr;  // heap_caps_malloc 原始指针(含 16B 对齐余量, free / 指针归属判定用)
static uint8_t* g_wolfSslPool = nullptr;     // 16 字节对齐后的池基址(free-list 在此之上)

// [free-list 分配器] 首次适配 + 相邻合并。块头存于 payload 之前 kPoolHdrStride 字节: {size(不含头), free, next*}。
struct MemBlk { size_t size; bool free; MemBlk* next; };
static MemBlk* g_poolHead = nullptr;
static portMUX_TYPE g_poolMux = portMUX_INITIALIZER_UNLOCKED;  // 跨任务锁: 下载(worker)与 ReaderApi/WS 可能并发走 wolfSSL
static bool g_poolInit = false;
static int g_tlsActiveConns = 0;        // 活跃 TLS 连接引用计数(最后一个关闭才 free 池, 避免误清并发连接)
static size_t g_peakMallocSize = 0;     // [临时插桩] 本次 TLS 建连期间 wolfSSL 最大单次 malloc 字节数

// 作用: 判断 ptr 是否落在当前 TLS 沙箱(原始 malloc 区)内, 用于 free/realloc 路由到池还是全局堆。
//       单指针读取, 活跃连接生命周期内 g_wolfSslPoolRaw 稳定(引用计数>0 时 poolDeinit 不会执行), 无需加锁。
static bool poolOwns(const void* ptr) {
  if (!g_wolfSslPoolRaw || !ptr) return false;
  const uint8_t* pp = static_cast<const uint8_t*>(ptr);
  return pp >= g_wolfSslPoolRaw && pp < g_wolfSslPoolRaw + kWolfSslPoolSize + 16;
}
static void poolInit() {
  // 作用: heap_caps_malloc(16KB+16, MALLOC_CAP_8BIT) 从全局堆借一块连续 16KB 作 TLS 沙箱(仅首个连接借, 并发由引用计数保证不重复借)。
  //       借不到(启动早期堆碎片化成 largest 仅数 KB)则 g_poolInit 保持 false -> 后续 poolMalloc 自动回落全局堆, 握手照常成功(不 -79)。
  //       不可在 portENTER_CRITICAL 内调 heap_caps_malloc(持锁调堆有死锁风险), 故由 tlsArenaOnConnectStart 在临界区外调用。
  g_wolfSslPoolRaw = static_cast<uint8_t*>(heap_caps_malloc(kWolfSslPoolSize + 16, MALLOC_CAP_8BIT));
  if (!g_wolfSslPoolRaw) return;
  uintptr_t base = reinterpret_cast<uintptr_t>(g_wolfSslPoolRaw);
  base = (base + 15) & ~static_cast<uintptr_t>(15);   // 向上对齐到 16 字节, 保证 MemBlk 头与 payload 均 16 对齐
  g_wolfSslPool = reinterpret_cast<uint8_t*>(base);
  MemBlk* b = reinterpret_cast<MemBlk*>(g_wolfSslPool);
  b->size = kWolfSslPoolSize - kPoolHdrStride;
  b->free = true;
  b->next = nullptr;
  g_poolHead = b;
  g_poolInit = true;
}
// 作用: 全部 TLS 连接关闭(引用计数归零)时把 16KB 沙箱归还全局堆, 让蓝牙随时能拿到连续内存。幂等。
static void poolDeinit() {
  if (g_wolfSslPoolRaw) { heap_caps_free(g_wolfSslPoolRaw); g_wolfSslPoolRaw = nullptr; }
  g_wolfSslPool = nullptr;
  g_poolHead = nullptr;
  g_poolInit = false;
}
static void* poolMalloc(size_t size) {
  if (size == 0) return nullptr;
  portENTER_CRITICAL(&g_poolMux);
  if (g_poolInit && g_wolfSslPool) {  // 沙箱已借到才走池内分配; 否则直接落全局堆兜底
    size_t aligned = (size + 7) & ~static_cast<size_t>(7);  // 8 字节对齐(payload 落点仍 16 对齐: 头步长 16)
    for (MemBlk* b = g_poolHead; b; b = b->next) {
      if (b->free && b->size >= aligned) {
        if (b->size >= aligned + kPoolHdrStride + 8) {  // 剩余够放一个头才拆分
          MemBlk* nb = reinterpret_cast<MemBlk*>(reinterpret_cast<uint8_t*>(b) + kPoolHdrStride + aligned);
          nb->size = b->size - aligned - kPoolHdrStride;
          nb->free = true;
          nb->next = b->next;
          b->size = aligned;
          b->next = nb;
        }
        b->free = false;
        void* r = reinterpret_cast<uint8_t*>(b) + kPoolHdrStride;
        if (size > g_peakMallocSize) g_peakMallocSize = size;  // [临时插桩] 记录池内分配峰值
        portEXIT_CRITICAL(&g_poolMux);
        return r;
      }
    }
    // 池内放不下(沙箱溢出) -> 落到下面的全局堆兜底, 而非返回 NULL(避免 -79)
  }
  portEXIT_CRITICAL(&g_poolMux);
  void* p = heap_caps_malloc(size, MALLOC_CAP_8BIT);  // 兜底: 池未借到 / 池满 -> 全局堆, 与原默认行为一致, 保证握手不失败
  if (p) {  // [临时插桩] 记录全局堆分配峰值(走兜底路径时 g_poolInit=false, 仍受同一把锁保护)
    portENTER_CRITICAL(&g_poolMux);
    if (size > g_peakMallocSize) g_peakMallocSize = size;
    portEXIT_CRITICAL(&g_poolMux);
  }
  return p;
}
static void poolFree(void* ptr) {
  if (!ptr) return;
  portENTER_CRITICAL(&g_poolMux);
  if (poolOwns(ptr)) {  // 池内块: 标记空闲 + 相邻合并(前向+后向), 连接关闭即回收
    MemBlk* b = reinterpret_cast<MemBlk*>(reinterpret_cast<uint8_t*>(ptr) - kPoolHdrStride);
    b->free = true;
    for (MemBlk* c = g_poolHead; c && c->next; ) {
      if (c->free && c->next->free) {
        c->size += kPoolHdrStride + c->next->size;
        c->next = c->next->next;
      } else {
        c = c->next;
      }
    }
    portEXIT_CRITICAL(&g_poolMux);
    return;
  }
  portEXIT_CRITICAL(&g_poolMux);
  heap_caps_free(ptr);  // 兜底: 池未借到/池溢出分配的全局堆块
}
static void* poolRealloc(void* ptr, size_t size) {
  if (!ptr) return poolMalloc(size);
  if (size == 0) { poolFree(ptr); return nullptr; }
  if (poolOwns(ptr)) {  // 池内块: 取旧尺寸 -> 池内(或溢出到全局堆)新分配 -> 搬运 -> 释放旧块
    size_t old;
    portENTER_CRITICAL(&g_poolMux);
    old = reinterpret_cast<MemBlk*>(reinterpret_cast<uint8_t*>(ptr) - kPoolHdrStride)->size;
    portEXIT_CRITICAL(&g_poolMux);
    void* np = poolMalloc(size);
    if (!np) return nullptr;
    memcpy(np, ptr, old < size ? old : size);
    poolFree(ptr);
    return np;
  }
  return heap_caps_realloc(ptr, size, MALLOC_CAP_8BIT);  // 兜底: 原就是全局堆块
}

// [临时插桩] 重置 / 读取本次 TLS 建连期间的 wolfSSL 单次 malloc 峰值。
//   受 g_poolMux 保护(与 poolMalloc 同锁), 插桩期间 wolfSSL 分配被串行化, 读峰值安全。
static void resetPeakMalloc() {
  portENTER_CRITICAL(&g_poolMux);
  g_peakMallocSize = 0;
  portEXIT_CRITICAL(&g_poolMux);
}
static size_t getPeakMalloc() {
  portENTER_CRITICAL(&g_poolMux);
  size_t v = g_peakMallocSize;
  portEXIT_CRITICAL(&g_poolMux);
  return v;
}

// [2026-08-27 TLS 动态沙箱 + 全局堆兜底] wolfSSL 全部内存优先重定向到 16KB 动态池(free-list 分配器), 借不到/溢出自动回落全局堆。
//   free_cb 逐块真释放(连接关闭即回收, 池内相邻合并), realloc 走 malloc+memcpy+free 语义。跨任务并发由 g_poolMux 串行化。
//   回退 heap_caps 直通: 把下方三个回调改回 heap_caps_malloc/free/realloc(并删掉 g_wolfSslPool/上述分配器)。
bool g_tlsAllocInstalled = false;  // wolfSSL_SetAllocators 是否已安装(只装一次, 连接关闭复位后下次惰性重装)
void tlsArenaInstall() {
  if (g_tlsAllocInstalled) return;
  g_tlsAllocInstalled = true;
  // 作用: wolfSSL_SetAllocators(malloc_cb, free_cb, realloc_cb): 把 wolfSSL 全部内存分配重定向到 pool* 封装。
  //       【当前本设备禁用沙箱】tlsArenaOnConnectStart 不再调 poolInit, g_poolInit 恒 false, 故 poolMalloc/poolFree/poolRealloc
  //       的 fallback 分支全部走 heap_caps_malloc/free/realloc —— 即 wolfSSL 直连全局堆(pre-pool 基线, 小请求可正常握手+传输)。
  //       回调签名 void*(size_t)/void(void*)/void*(void*,size_t) 匹配(本构建未开 WOLFSSL_STATIC_MEMORY/DEBUG_MEMORY)。
  //       free_cb 逐块真释放(否则每次握手产生的 CTX/SSL/record/cert 块永久泄漏 -> 多次连接后内存枯竭 -> lwIP 拿不到 socket -> abort)。
  wolfSSL_SetAllocators(
      [](size_t size) -> void* { return poolMalloc(size); },                  // malloc: 当前 g_poolInit=false -> 全部回落 heap_caps
      [](void* ptr) { poolFree(ptr); },                                     // free: poolOwns=false -> heap_caps_free
      [](void* ptr, size_t size) -> void* { return poolRealloc(ptr, size); });  // realloc: poolOwns=false -> heap_caps_realloc
  if (Serial) Serial.printf("[TLS] allocator: global heap (reserved pool disabled on this 301KB device)\n");
}

// 作用: 每个 TLS 连接建立前调用。仅保证分配器已安装; 不再借 16KB 沙箱(本设备 DRAM 太紧, 借走会把全局 largest 压到 ~1.8KB
//   致传输阶段 OOM)。g_poolInit 保持 false -> pool* 分配器全部回落 heap_caps(等效 pre-pool 基线)。引用计数仅作并发计数保留。
void tlsArenaOnConnectStart() {
  tlsArenaInstall();
  portENTER_CRITICAL(&g_poolMux);
  ++g_tlsActiveConns;
  portEXIT_CRITICAL(&g_poolMux);
  // 不调 poolInit(): 沙箱禁用, 全部 TLS 内存走全局堆
}

// 作用: 每个连接关闭后调用。引用计数 -1(并发计数用); 沙箱已禁用, 无 16KB 可归还(全部 TLS 内存本就在全局堆, 随 wolfSSL_free 正常回收)。
void tlsArenaOnStop() {
  portENTER_CRITICAL(&g_poolMux);
  if (g_tlsActiveConns > 0) --g_tlsActiveConns;
  portEXIT_CRITICAL(&g_poolMux);
  // 未借沙箱, 无需 poolDeinit()
}

// 作用: 供 main.cpp 在任意 HTTPS 之前主动安装分配器(可选; 不调用也会在建连时惰性安装)。
void initTlsArena() { tlsArenaInstall(); }

// 作用: stop() 调用, 复位分配器安装标志, 使下次建连重新惰性安装(幂等)。无竞技场可释放。
void tlsArenaFree() {
  g_tlsAllocInstalled = false;
}


int SecureClient::connectWithMethod(const char* host, uint16_t port, void* method, const char* label) {
#if defined(FREEINK_WOLFSSL_DEBUG)
  // Routes wolfSSL's internal trace through wolfSSL_Arduino_Serial_Print (the
  // application provides that hook). Shows exactly where a handshake stalls.
  static bool debugEnabled = false;
  if (!debugEnabled) {
    wolfSSL_Debugging_ON();
    debugEnabled = true;
  }
#endif
  const uint32_t started = millis();
  stop();
  // 作用: _transport.connect(host, port, timeout_ms) -> bool：带超时的 TCP 建连(内部完成 DNS 解析 + SYN/SYN-ACK 三次握手)。
  //       跨境/弱网路径常间歇性丢 SYN，单次 connect 默认超时短易失败；这里对 TCP 建连做多次重试 + 退避，
  //       每次给 15s 超时，模拟桌面 OS 的多重 SYN 重传，提高在丢包路径上的建连成功率。
  //       重试仅覆盖 TCP 层；TLS 握手失败不在此重试(由 connect() 的 TLS 版本回退处理)。
  constexpr int kTcpMaxAttempts = 3;
  constexpr uint32_t kTcpTimeoutMs = 15000;
  constexpr uint32_t kTcpBackoffMs = 500;
  bool tcpOk = false;
  for (int attempt = 1; attempt <= kTcpMaxAttempts; ++attempt) {
    if (_transport.connect(host, port, kTcpTimeoutMs)) {
      tcpOk = true;
      break;
    }
    if (Serial) {
      Serial.printf("[SecureClient] TCP connect failed (attempt %d/%d, %s): %s:%u\n",
                     attempt, kTcpMaxAttempts, label, host, port);
    }
    _transport.stop();                     // 清理半开 socket，下次重试从干净状态开始
    if (attempt < kTcpMaxAttempts) delay(kTcpBackoffMs);  // 退避后重试
  }
  if (!tcpOk) {
    if (Serial) {
      Serial.printf("[SecureClient] TCP connect gave up after %d attempts (%s): %s:%u\n",
                    kTcpMaxAttempts, label, host, port);
    }
    return 0;
  }

  tlsArenaOnConnectStart();   // 惰性安装 16KB 动态池分配器(建连借全局堆, 连接关闭即归还, 不常驻; 借不到自动回落全局堆)
  resetPeakMalloc();          // [临时插桩] 从 CTX 创建开始统计 wolfSSL 最大单次 malloc
  auto logPeak = [label](const char* result) {
    if (Serial) Serial.printf("[SecureClient] handshake peak malloc %zu bytes (%s, %s)\n", getPeakMalloc(), label, result);
  };

  auto* ctx = wolfSSL_CTX_new(static_cast<WOLFSSL_METHOD*>(method));
  if (!ctx) {
    if (Serial) Serial.printf("[SecureClient] CTX alloc failed (%s), free heap %u\n", label, (unsigned)ESP.getFreeHeap());
    logPeak("ctx fail");
    _transport.stop();
    return 0;
  }
  _ctx = ctx;

  if (_insecure) {
    wolfSSL_CTX_set_verify(ctx, WOLFSSL_VERIFY_NONE, nullptr);
  } else if (_rootCA) {
    wolfSSL_CTX_load_verify_buffer(ctx, reinterpret_cast<const unsigned char*>(_rootCA),
                                   strlen(_rootCA), WOLFSSL_FILETYPE_PEM);
  }
  wolfSSL_SetIORecv(ctx, &SecureClient::wcRecv);
  wolfSSL_SetIOSend(ctx, &SecureClient::wcSend);

  auto* ssl = wolfSSL_new(ctx);
  if (!ssl) {
    if (Serial) Serial.printf("[SecureClient] SSL alloc failed (%s), free heap %u\n", label, (unsigned)ESP.getFreeHeap());
    logPeak("ssl fail");
    stop();
    return 0;
  }
  _ssl = ssl;
  wolfSSL_SetIOReadCtx(ssl, this);
  wolfSSL_SetIOWriteCtx(ssl, this);
  wolfSSL_UseSNI(ssl, WOLFSSL_SNI_HOST_NAME, host, strlen(host));
#if defined(WOLFSSL_TLS13) && defined(HAVE_CURVE25519)
  // MEMFIX-PORT: pin the TLS 1.3 key_share to X25519. wolfSSL's default is a
  // P-256 share, generated with fast-math bignums that WOLFSSL_SMALL_STACK
  // heap-allocates at ~4KB apiece (FP_MAX_BITS-sized) -- at the free-heap
  // levels a reading session leaves (~45-50KB) that keygen fails with MP_MEM
  // and the ClientHello is never sent. Curve25519 uses fixed 32-byte field
  // arithmetic with no bignum temporaries. A server without X25519 answers
  // with a HelloRetryRequest and wolfSSL falls back to its group list.
  wolfSSL_UseKeyShare(ssl, WOLFSSL_ECC_X25519);
#endif

  // The recv callback is non-blocking (returns WANT_READ when no bytes are
  // buffered), so wolfSSL_connect must be retried across handshake round-trips
  // rather than called once.
  const uint32_t deadline = millis() + 15000;
  int ret;
  while ((ret = wolfSSL_connect(ssl)) != WOLFSSL_SUCCESS) {
    const int err = wolfSSL_get_error(ssl, ret);
    if (!isWantIo(err)) {
      if (Serial) Serial.printf("[SecureClient] wolfSSL_connect failed (%s): %d\n", label, err);
      logPeak("handshake fail");
      stop();
      return 0;
    }
    if (static_cast<int32_t>(millis() - deadline) >= 0) {
      if (Serial) {
        Serial.printf("[SecureClient] handshake timeout (%s): last err %d, transport %s, free heap %u\n", label, err,
                      _transport.connected() ? "up" : "down", (unsigned)ESP.getFreeHeap());
      }
      logPeak("handshake timeout");
      stop();
      return 0;
    }
    delay(5);
  }
  _connected = true;
  if (Serial) {
    Serial.printf("[SecureClient] handshake ok (%s): %s / %s in %lu ms\n", label, wolfSSL_get_version(ssl),
                  wolfSSL_get_cipher(ssl), (unsigned long)(millis() - started));
    logPeak("ok");
  }
  return 1;
}

int SecureClient::connect(const char* host, uint16_t port) {
  // 【网络门闩 2026-08-12】建连前先确认 WiFi 真正可用(WL_CONNECTED 且已拿到非 0 IP)。
  //   根因: 网络掉线后 localIP=0.0.0.0, 此时调 WiFi.hostByName / _transport.connect 必然失败,
  //   而失败清理路径会触达 lwIP 核心函数 udp_remove()(回收 DNS 用的 UDP pcb), 该函数要求持有
  //   TCPIP 核心锁; 调用方上下文(pthread/loopTask)未持锁 →
  //   "assert failed: udp_remove ... Required to lock TCPIP core functionality!" → 整机 reboot。
  //   本门闩在发起任何 DNS/connect 之前直接放弃, 绕过危险清理路径, 由调用方重试逻辑在恢复网络后重连。
  //   与 HttpDownloader::downloadToFileResume 已有的网络门闩(同样判据)保持一致, 覆盖 submitDevice /
  //   getDeviceId / getCloudList / getBookDetail / setTaskFinish / 图片下载等所有 HTTPS 入口。
  if (WiFi.status() != WL_CONNECTED || WiFi.localIP() == IPAddress(0, 0, 0, 0)) {
    if (Serial) {
      Serial.printf("[SecureClient] network down (WiFi.status=%d, localIP=%s); skip connect to %s:%u\n",
                    (int)WiFi.status(), WiFi.localIP().toString().c_str(), host, port);
    }
    return 0;
  }
  // 【诊断 2026-08-12】HTTPS 建连前打印本机网络配置 + 域名解析结果,定位"同网电脑能访问、设备 TCP connect 失败"。
  //   常见根因:
  //   ① DHCP 未下发网关/DNS(localIP 有、gw/dns 为 0.0.0.0)→ 能连 AP 但无法路由到公网 / 无法解析域名;
  //   ② DNS 把域名解析到 IPv6(AAAA)而本机无 IPv6 路由 → TCP connect 失败(电脑有 Happy Eyeballs 自动回退 IPv4,ESP32 没有)。
  if (Serial) {
    IPAddress resolved;
    // 作用: WiFi.hostByName(host,&ip) -> int,用当前 DNS 解析 host;rc=1 成功、<=0 失败(填入 resolved)
    const int dnsRc = WiFi.hostByName(host, resolved);
    Serial.printf("[SecureClient][DIAG] host=%s resolved=%s dnsRc=%d\n", host,
                   resolved.toString().c_str(), dnsRc);
    Serial.printf("[SecureClient][DIAG] local=%s gw=%s mask=%s dns0=%s dns1=%s\n",
                   WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str(),
                   WiFi.subnetMask().toString().c_str(), WiFi.dnsIP(0).toString().c_str(),
                   WiFi.dnsIP(1).toString().c_str());
  }
  // Negotiate the highest mutually supported version rather than pinning TLS 1.3:
  // self-hosted / Let's Encrypt nginx often tops out at TLS 1.2, and a 1.3-only
  // client fails those handshakes outright. v23 still selects 1.3 when the peer
  // offers it (WOLFSSL_TLS13 is enabled) and falls back to 1.2 otherwise.
  if (connectWithMethod(host, port, wolfSSLv23_client_method(), "auto")) return 1;

  // Some TLS 1.2-only servers are intolerant of a TLS 1.3-capable ClientHello
  // and abort with a fatal handshake_failure alert. Retry with an explicit
  // TLS 1.2 ClientHello before giving up.
  if (Serial) Serial.println("[SecureClient] retrying with TLS 1.2-only handshake");
  return connectWithMethod(host, port, wolfTLSv1_2_client_method(), "tls1.2");
}

int SecureClient::connect(IPAddress ip, uint16_t port) {
  char host[16];
  snprintf(host, sizeof(host), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
  return connect(host, port);
}

size_t SecureClient::write(const uint8_t* buf, size_t size) {
  if (!_connected) return 0;
  const int n = wolfSSL_write(static_cast<WOLFSSL*>(_ssl), buf, size);
  return n > 0 ? static_cast<size_t>(n) : 0;
}

int SecureClient::read(uint8_t* buf, size_t size) {
  if (!_connected) return -1;
  auto* ssl = static_cast<WOLFSSL*>(_ssl);
  const int n = wolfSSL_read(ssl, buf, size);
  if (n > 0) return n;

  const int err = wolfSSL_get_error(ssl, n);
  if (isWantIo(err)) return 0;
  if (err == WOLFSSL_ERROR_ZERO_RETURN) {
    _connected = false;
    return 0;
  }
  _connected = false;
  return -1;
}

int SecureClient::available() {
  if (!_connected) return 0;
  return wolfSSL_pending(static_cast<WOLFSSL*>(_ssl)) + _transport.available();
}

void SecureClient::stop() {
  if (_ssl) { wolfSSL_free(static_cast<WOLFSSL*>(_ssl)); _ssl = nullptr; }
  if (_ctx) { wolfSSL_CTX_free(static_cast<WOLFSSL_CTX*>(_ctx)); _ctx = nullptr; }
  _transport.stop();
  _connected = false;
  _sendStallCount = 0;  // 重置写停滞计数(下次建连从干净状态计起)
  tlsArenaOnStop();   // 连接关闭: wolfSSL 块已 poolFree 回收并合并, 无需额外动作
  tlsArenaFree();   // 复位分配器安装标志(无竞技场可释放); 下一建连惰性重装
}

uint8_t SecureClient::connected() { return _connected && _transport.connected(); }

#else  // !FREEINK_NET_WOLFSSL — inert stub so the SDK builds without wolfSSL.

int SecureClient::connect(const char* host, uint16_t port) {
  (void)host; (void)port;
  if (Serial) Serial.println("[SecureClient] TLS 1.3 unavailable: build with -DFREEINK_NET_WOLFSSL=1");
  return 0;
}
int SecureClient::connect(IPAddress ip, uint16_t port) { (void)ip; (void)port; return 0; }
size_t SecureClient::write(const uint8_t* buf, size_t size) { (void)buf; (void)size; return 0; }
int SecureClient::read(uint8_t* buf, size_t size) { (void)buf; (void)size; return -1; }
int SecureClient::available() { return 0; }
void SecureClient::stop() { _transport.stop(); _connected = false; }
uint8_t SecureClient::connected() { return 0; }

#endif

// --- transport-agnostic single-byte helpers (shared) ---
size_t SecureClient::write(uint8_t b) { return write(&b, 1); }
int SecureClient::read() {
  uint8_t b;
  return read(&b, 1) == 1 ? b : -1;
}
int SecureClient::peek() { return -1; }
void SecureClient::flush() {}

}  // namespace freeink
