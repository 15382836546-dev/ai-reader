#include "Logging.h"

#include <BoardConfig.h>
#include <esp_rom_sys.h>

#include <string>

#define MAX_ENTRY_LEN 256
#define MAX_LOG_LINES 16

// Simple ring buffer log, useful for error reporting when we encounter a crash
RTC_NOINIT_ATTR char logMessages[MAX_LOG_LINES][MAX_ENTRY_LEN];
RTC_NOINIT_ATTR size_t logHead = 0;
// Magic word written alongside logHead to detect uninitialized RTC memory.
// RTC_NOINIT_ATTR is not zeroed on cold boot, so logHead may appear in-range
// (0..MAX_LOG_LINES-1) by chance even though logMessages is garbage. The magic
// value is only set by clearLastLogs(), so its absence means the buffer was
// never properly initialized.
RTC_NOINIT_ATTR uint32_t rtcLogMagic;
static constexpr uint32_t LOG_RTC_MAGIC = 0xDEADBEEF;

void addToLogRingBuffer(const char* message) {
  // Add the message to the ring buffer, overwriting old messages if necessary.
  // If the magic is wrong or logHead is out of range (RTC_NOINIT_ATTR garbage
  // on cold boot), clear the entire buffer so subsequent reads are safe.
  if (rtcLogMagic != LOG_RTC_MAGIC || logHead >= MAX_LOG_LINES) {
    memset(logMessages, 0, sizeof(logMessages));
    logHead = 0;
    rtcLogMagic = LOG_RTC_MAGIC;
  }
  strncpy(logMessages[logHead], message, MAX_ENTRY_LEN - 1);
  logMessages[logHead][MAX_ENTRY_LEN - 1] = '\0';
  logHead = (logHead + 1) % MAX_LOG_LINES;
}

// Since logging can take a large amount of flash, we want to make the format string as short as possible.
// This logPrintf prepend the timestamp, level and origin to the user-provided message, so that the user only needs to
// provide the format string for the message itself.
void logPrintf(const char* level, const char* origin, const char* format, ...) {
  va_list args;
  va_start(args, format);
  char buf[MAX_ENTRY_LEN];
  char* c = buf;
  // add timestamp, level and origin
  {
    unsigned long ms = millis();
    int len = snprintf(c, sizeof(buf), "[%lu] [%s] [%s] ", ms, level, origin);
    // error while writing => return
    if (len < 0) {
      va_end(args);
      return;
    }
    // clamp c to be in buffer range
    c += std::min(len, MAX_ENTRY_LEN);
  }
  // add the user message
  {
    int len = vsnprintf(c, sizeof(buf) - (c - buf), format, args);
    if (len < 0) {
      va_end(args);
      return;
    }
  }
  va_end(args);
#if FREEINK_LOG_TRANSPORT == FREEINK_LOG_TRANSPORT_ROM_PRINTF
  // IDF/ROM console path for boards monitored over USB-Serial-JTAG, where the
  // HW CDC `operator bool` reads false under `pio device monitor` and logs would
  // otherwise be silently dropped (e.g. Sticky). In TinyUSB/OTG mode (USB_MODE=0)
  // the CDC object is USBCDC and operator bool tracks the host connection instead.
  esp_rom_printf("%s", buf);
#else
  if (logSerial) {
    logSerial.print(buf);
  }
#endif
  addToLogRingBuffer(buf);
}

// ===========================================================================
// [2026-08-25 修复] MySerialImpl 静态成员 + Print 接口定义补全
// 根因: Logging.h 仅【声明】了 MySerialImpl::instance(静态成员) 与 write/flush/printf,
//   却从未提供 out-of-class 定义 → 所有 Serial.xxx(Serial 被 #define 成 MySerialImpl::instance)
//   在链接期报 undefined reference。本段把缺失的定义补齐, 全部转发到真实串口 logSerial,
//   使 Serial 代理(begin/print/println/printf/write/flush/operator bool)完整可用。
// ===========================================================================

// 作用: 提供 MySerialImpl 静态实例的唯一定义(Logging.h:88 仅声明)。Serial 宏即展开为
//       MySerialImpl::instance, 缺此定义则整个 Serial 代理在链接期 undefined。
// 【入参】无。【返回值】无(静态对象, 由链接器分配存储)。
MySerialImpl MySerialImpl::instance;

// 作用: Print::write(uint8_t) 转发到真实串口。
// 【入参】b — 待写单字节。【返回值】size_t — 实际写入字节数(来自 logSerial.write)。
size_t MySerialImpl::write(uint8_t b) { return logSerial.write(b); }

// 作用: Print::write(const uint8_t*, size_t) 转发到真实串口(批量写)。
// 【入参】buffer — 数据指针; size — 字节数。【返回值】size_t — 实际写入字节数。
size_t MySerialImpl::write(const uint8_t* buffer, size_t size) { return logSerial.write(buffer, size); }

// 作用: Print::flush() 转发到真实串口(冲刷发送缓冲)。【入参】无。【返回值】无。
void MySerialImpl::flush() { logSerial.flush(); }

// 作用: 变参格式化并输出到真实串口(Serial.printf 的落地实现)。底层 HardwareSerial/HWCDC/USBCDC
//   均无公开 vprintf, 故先用 vsnprintf 格式化到栈缓冲(256B, 诊断文本远小于此), 再 logSerial.print。
// 【入参】format — printf 格式串; ... — 变参列表。【返回值】size_t — 本应写入的字符数
//       (vsnprintf 返回值, 截断时返回被截断前的完整长度; 格式化失败返回 0)。
size_t MySerialImpl::printf(const char* format, ...) {
  va_list ap;
  va_start(ap, format);
  char buf[256];
  int n = vsnprintf(buf, sizeof(buf), format, ap);  // 截断到 255B + \0
  va_end(ap);
  if (n < 0) return 0;
  logSerial.print(buf);  // buf 以 \0 结尾, 按 C 串输出
  return static_cast<size_t>(n);
}

std::string getLastLogs() {
  if (rtcLogMagic != LOG_RTC_MAGIC) {
    return {};
  }
  std::string output;
  for (size_t i = 0; i < MAX_LOG_LINES; i++) {
    size_t idx = (logHead + i) % MAX_LOG_LINES;
    if (logMessages[idx][0] != '\0') {
      const size_t len = strnlen(logMessages[idx], MAX_ENTRY_LEN);
      output.append(logMessages[idx], len);
    }
  }
  return output;
}

// Checks whether the RTC log state is consistent: rtcLogMagic must equal
// LOG_RTC_MAGIC and logHead must be in 0..MAX_LOG_LINES-1. Returns true if
// corruption is detected, in which case rtcLogMagic is still invalid and
// logMessages may contain garbage. Callers (e.g. HalSystem::begin on the
// panic-reboot path) must call clearLastLogs() after a true result to fully
// reinitialize the ring buffer and stamp the magic before getLastLogs() is used.
bool sanitizeLogHead() {
  if (rtcLogMagic != LOG_RTC_MAGIC || logHead >= MAX_LOG_LINES) {
    logHead = 0;
    return true;
  }
  return false;
}

void clearLastLogs() {
  for (size_t i = 0; i < MAX_LOG_LINES; i++) {
    logMessages[i][0] = '\0';
  }
  logHead = 0;
  rtcLogMagic = LOG_RTC_MAGIC;
}
