from pathlib import Path

Import("env")


PROJECT_DIR = Path(env.subst("$PROJECT_DIR"))
MARKER = "/* CrossPoint wolfSSL compatibility overrides */"
OVERRIDES = f"""

{MARKER}
/* COMPAT-ESPIDF: 新版 Arduino-wolfSSL(PlatformIO)在 settings.h 里新增:
     #ifdef PLATFORMIO
       #ifdef ESP_PLATFORM
         #define WOLFSSL_ESPIDF      // settings.h:272
       #endif
     #endif
   但 PlatformIO 的 Arduino-ESP32 构建中 PLATFORMIO / ESP_PLATFORM / ARDUINO
   三者【同时】被定义(Arduino-ESP32 本就架在 ESP-IDF 上), 于是
   WOLFSSL_ESPIDF 与 ARDUINO 同时成立, settings.h:3581 的
     #if defined(WOLFSSL_ESPIDF) && defined(ARDUINO)
       #error "Found both ESPIDF and ARDUINO. Pick one."
   被触发 -> 整个 wolfSSL 库编译失败。
   本项目是 Arduino 框架构建, 必须走 ARDUINO 这一支; 且本库此前可用版本
   本就不定义 WOLFSSL_ESPIDF(走通用 C 实现)。
   user_settings.h 经 #ifdef WOLFSSL_USER_SETTINGS 在 settings.h:317-318 被
   include, 位置在 272 的定义【之后】、3581 的 #error【之前】, 故在此 #undef
   可有效中和。esp32_* 硬件加速文件整体包在 #if defined(WOLFSSL_ESPIDF) 内,
   关掉后自动回退到通用 C 实现(功能正确, 仅稍慢)。 */
#undef WOLFSSL_ESPIDF
#undef NO_DH
#ifndef HAVE_FFDHE_2048
#define HAVE_FFDHE_2048
#endif
/* MEMFIX-PORT: 8192 handles up to RSA-4096 keys (the public-CA maximum,
   ISRG Root X1 included) with half the per-bignum heap of 16384: with
   WOLFSSL_SMALL_STACK each fast-math temp is FP_MAX_BITS/8 * 2 bytes on the
   heap, and TLS cert verification allocates dozens at once. */
#undef FP_MAX_BITS
#define FP_MAX_BITS 8192
/* MEMFIX-IMG: 无 PSRAM 板(~320KB DRAM)稳态空闲堆仅 ~29KB(WS 拆连后)。wolfSSL 默认
   输入/输出记录缓冲各 16KB(共 ~38KB), TLS 握手在 ~29KB 下必 alloc failed。这里把
   RECORD_SIZE 缩小并开 STATIC_CHUNKS_ONLY(输出缓冲也 = RECORD_SIZE 且不动态扩容),
   使握手初始占用可控(2×RECORD_SIZE + CTX/SSL 结构体 ~6KB)。
   [2026-11-21 吞吐优化·中档] RECORD_SIZE 8192 -> 12288(+8KB/连接): 配合 HttpDownloader
   kChunk 7168 -> 11264, 把每段 Range 请求的 body 从 ~7KB 提到 ~11KB, 分段循环数减 ~1/3,
   大文件下载整体提速(每段一个完整 HTTP 请求/响应循环的固定开销 ≈ RTT+解析)。
   代价: 每条 TLS 连接握手/传输期临时内存 16+8=~24KB -> 24+12=~36KB(SSL_new 时分配、
   SSL_free 时回收, 全局堆), 且作用于所有 wolfSSL 连接(API/上报/OTA 同受影响)。
   风险: 下载期堆最低水位若 < ~36KB 会握手 alloc failed(-342/-112), 由 runGetWolf 的
   kConnRetries 重连兜底但仍可能失败。回滚: 本值改回 8192 + HttpDownloader kChunk 改回 7168。
   观测手段: 串口 "[SecureClient] handshake peak malloc" 与 HttpDownloader 每段
   "free=xxKB largest=xxKB" 日志; 若 peak 接近 largest 需回滚。
   注意: 该缩减对 12288 以内的握手 flight 仍够用(TLS1.3 首段加密 flight 常 ~5KB, 远小于 12288)。 */
#ifndef RECORD_SIZE
#define RECORD_SIZE 12288
#endif
#ifndef STATIC_CHUNKS_ONLY
#define STATIC_CHUNKS_ONLY
#endif
"""


def patch_user_settings(path: Path) -> None:
    text = path.read_text()
    if MARKER in text:
        text = text.split(MARKER, 1)[0].rstrip()
    path.write_text(text + OVERRIDES + "\n")
    print(f"Patched wolfSSL settings: {path.relative_to(PROJECT_DIR)}")


for settings in PROJECT_DIR.glob(".pio/libdeps/*/Arduino-wolfSSL/src/user_settings.h"):
    patch_user_settings(settings)
