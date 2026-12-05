#pragma once

#include <Arduino.h>
#include <HardwareSerial.h>
// 【2026-10-28】USB 模式感知：ARDUINO_USB_MODE 决定 Serial 宏的真实类型。
//   - ARDUINO_USB_MODE=1 (HW JTAG CDC): Serial -> HWCDCSerial, 类型 HWCDC
//   - ARDUINO_USB_MODE=0 (Native/TinyUSB CDC, 本设备独占 U 盘模式用): Serial -> USBSerial, 类型 USBCDC
//   - ARDUINO_USB_CDC_ON_BOOT=0: Serial -> Serial0, 类型 HardwareSerial
// 必须随 USB 模式引入正确的头文件，否则下方 logSerial 的引用类型会绑定失败。
#if defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT
  #if defined(ARDUINO_USB_MODE) && ARDUINO_USB_MODE == 0
    #include <USBCDC.h>
  #else
    #include <HWCDC.h>
  #endif
#endif

#include <string>

/*
Define ENABLE_SERIAL_LOG to enable logging
Can be set in platformio.ini build_flags or as a compile definition

Define LOG_LEVEL to control log verbosity:
0 = ERR only
1 = ERR + INF
2 = ERR + INF + DBG
If not defined, defaults to 0

If you have a legitimate need for raw Serial access (e.g., binary data,
special formatting), use the underlying logSerial object directly:
    logSerial.printf("Special case: %d\n", value);
    logSerial.write(binaryData, length);

The logSerial reference (defined below) points to the real Serial object and
won't trigger deprecation warnings.
*/

#ifndef LOG_LEVEL
#define LOG_LEVEL 0
#endif

// 【2026-10-28】logSerial 的引用类型必须严格匹配 Serial 宏在本 build 下展开成的真实类型。
// 具体分支与 framework cores/esp32/HardwareSerial.h 的 Serial 宏定义保持一致：
//   CDC_ON_BOOT=1 && USB_MODE=0 -> Serial=USBSerial(USBCDC) -> 绑定 USBCDC&
//   CDC_ON_BOOT=1 && USB_MODE=1 -> Serial=HWCDCSerial(HWCDC) -> 绑定 HWCDC&
//   CDC_ON_BOOT=0                -> Serial=Serial0(HardwareSerial) -> 绑定 HardwareSerial&
// 注意：下方 #define Serial MySerialImpl::instance 尚未生效，此处 Serial 仍指向真实串口对象。
#if defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT
  #if defined(ARDUINO_USB_MODE) && ARDUINO_USB_MODE == 0
    // Native/TinyUSB CDC 模式：Serial 展开为 USBSerial，类型为 USBCDC。
    static USBCDC& logSerial = Serial;
    #define LOG_SERIAL_HAS_TX_TIMEOUT 1
  #else
    // HW JTAG CDC 模式：Serial 展开为 HWCDCSerial，类型为 HWCDC。
    static HWCDC& logSerial = Serial;
    #define LOG_SERIAL_HAS_TX_TIMEOUT 1
  #endif
#else
  // 无 CDC on boot：Serial 展开为 Serial0（UART0），类型为 HardwareSerial。
  static HardwareSerial& logSerial = Serial;
  #define LOG_SERIAL_HAS_TX_TIMEOUT 0
#endif

// 【2026-11-06】TX 超时垫片: setTxTimeoutMs 是 HWCDC/USBCDC 独有成员(HardwareSerial 没有)。
//   CDC 模式: 透传给 logSerial(USB 主机不在时 write 会阻塞, 需要超时兜底);
//   UART0 模式: no-op —— UART 硬件线字节按波特率恒速发出, 无论有没有接收方都不阻塞, 超时无意义。
//   调用点(main.cpp 里"临时放宽 10s / 恢复 1ms"等)统一走本函数, 两种日志出口共用一套代码。
#if LOG_SERIAL_HAS_TX_TIMEOUT
inline void logSetTxTimeoutMs(unsigned long ms) { logSerial.setTxTimeoutMs(ms); }
#else
inline void logSetTxTimeoutMs(unsigned long) {}
#endif

void logPrintf(const char* level, const char* origin, const char* format, ...);

#ifdef ENABLE_SERIAL_LOG
#if LOG_LEVEL >= 0
#define LOG_ERR(origin, format, ...) logPrintf("ERR", origin, format "\n", ##__VA_ARGS__)
#else
#define LOG_ERR(origin, format, ...)
#endif

#if LOG_LEVEL >= 1
#define LOG_INF(origin, format, ...) logPrintf("INF", origin, format "\n", ##__VA_ARGS__)
#else
#define LOG_INF(origin, format, ...)
#endif

#if LOG_LEVEL >= 2
#define LOG_DBG(origin, format, ...) logPrintf("DBG", origin, format "\n", ##__VA_ARGS__)
#else
#define LOG_DBG(origin, format, ...)
#endif
#else
#define LOG_DBG(origin, format, ...)
#define LOG_ERR(origin, format, ...)
#define LOG_INF(origin, format, ...)
#endif

std::string getLastLogs();
void clearLastLogs();
// Validates the RTC log state (magic word + logHead range). Returns true if
// corruption was detected (magic mismatch or logHead out of range), meaning
// logMessages is untrusted garbage. Callers should call clearLastLogs() when
// this returns true so getLastLogs() does not dump corrupt data into crash reports.
bool sanitizeLogHead();

class MySerialImpl : public Print {
 public:
  void begin(unsigned long baud) { logSerial.begin(baud); }

  // Support boolean conversion for compatibility with code like:
  //   if (Serial) or while (!Serial)
  operator bool() const { return logSerial; }

  size_t printf(const char* format, ...);
  size_t write(uint8_t b) override;
  size_t write(const uint8_t* buffer, size_t size) override;
  void flush() override;
  static MySerialImpl instance;
};

#ifdef Serial
#undef Serial
#endif
#define Serial MySerialImpl::instance
