#include "HalSystem.h"

#include <string>

#include "Arduino.h"
#include "HalStorage.h"
#include "Logging.h"
#include "esp_debug_helpers.h"
#include "esp_private/esp_cpu_internal.h"
#include "esp_private/esp_system_attr.h"
#include "esp_private/panic_internal.h"

#define MAX_PANIC_STACK_DEPTH 32

RTC_NOINIT_ATTR char panicMessage[256];
RTC_NOINIT_ATTR HalSystem::StackFrame panicStack[MAX_PANIC_STACK_DEPTH];
// 异常帧里直接抓的崩溃原因，作为 panicMessage 为空的兜底：
// panicMessage 只在 panic_abort(details) 入口被填(见 panic.c:474 的 wrap)；
// 裸 CPU 异常(LoadProhibited 等)走 exception handler 直接进 panic_handler，不经 panic_abort，
// 故 panicMessage 恒空。但 panic_print_backtrace 在所有 panic 路径都会拿到 XtExcFrame(含 exccause/pc/excvaddr)。
RTC_NOINIT_ATTR uint32_t panicExccause = 0;  // XtExcFrame.exccause：异常原因码
RTC_NOINIT_ATTR uint32_t panicFaultPc = 0;   // XtExcFrame.pc：故障指令地址
RTC_NOINIT_ATTR uint32_t panicFaultAddr = 0; // XtExcFrame.excvaddr：故障访问地址(如 NULL 解引用)

extern "C" {

void __real_panic_abort(const char* message);
void __real_panic_print_backtrace(const void* frame, int core);

static DRAM_ATTR const char PANIC_REASON_UNKNOWN[] = "(unknown panic reason)";
void IRAM_ATTR __wrap_panic_abort(const char* message) {
  if (!message) message = PANIC_REASON_UNKNOWN;
  // IRAM-safe bounded copy (strncpy is not IRAM-safe in panic context)
  int i = 0;
  for (; i < (int)sizeof(panicMessage) - 1 && message[i]; i++) {
    panicMessage[i] = message[i];
  }
  panicMessage[i] = '\0';

  __real_panic_abort(message);
}

void IRAM_ATTR __wrap_panic_print_backtrace(const void* frame, int core) {
  if (!frame) {
    __real_panic_print_backtrace(frame, core);
    return;
  }

#if __riscv
  for (size_t i = 0; i < MAX_PANIC_STACK_DEPTH; i++) {
    panicStack[i].sp = 0;
  }

  // Copied from components/esp_system/port/arch/riscv/panic_arch.c
  uint32_t sp = (uint32_t)((RvExcFrame*)frame)->sp;
  const int per_line = 8;
  int depth = 0;
  for (int x = 0; x < 1024; x += per_line * sizeof(uint32_t)) {
    uint32_t* spp = (uint32_t*)(sp + x);
    // panic_print_hex(sp + x);
    // panic_print_str(": ");
    panicStack[depth].sp = sp + x;
    for (int y = 0; y < per_line; y++) {
      // panic_print_str("0x");
      // panic_print_hex(spp[y]);
      // panic_print_str(y == per_line - 1 ? "\r\n" : " ");
      panicStack[depth].spp[y] = spp[y];
    }

    depth++;
    if (depth >= MAX_PANIC_STACK_DEPTH) {
      break;
    }
  }
#else
  // Xtensa (ESP32-S3 等): 复用 IDF 的窗口化寄存器回溯。
  // esp_system/port/arch/xtensa/panic_arch.c 的 panic_print_backtrace() 正是用
  // (pc=xtf->pc, sp=xtf->a1, next_pc=xtf->a0) 初始化 esp_backtrace_frame_t，
  // 再交给 esp_backtrace_get_next_frame() 逐帧前进抓调用者。
  // esp_backtrace_get_next_frame 带 ESP_SYSTEM_IRAM_ATTR，panic 上下文安全。
  for (size_t i = 0; i < MAX_PANIC_STACK_DEPTH; i++) {
    panicStack[i].pc = 0;
    panicStack[i].sp = 0;
  }
  const esp_cpu_frame_t* xtf = (const esp_cpu_frame_t*)frame;
  // 直接从异常帧抓崩溃原因，作为 panicMessage 为空的兜底(见上方全局变量注释)
  panicExccause = xtf->exccause;
  panicFaultPc = xtf->pc;
  panicFaultAddr = xtf->excvaddr;
  esp_backtrace_frame_t bt;
  bt.pc = xtf->pc;          // 故障指令地址
  bt.sp = xtf->a1;          // 故障时的栈指针
  bt.next_pc = xtf->a0;     // 返回地址(调用者的 PC)
  bt.exc_frame = xtf;
  size_t depth = 0;
  // 先抓"故障帧"本身，再逐帧前进抓其调用者，直到 next_pc==0 或达到上限。
  // 每次进入循环先抓当前(已验证 sane)帧，再调用 get_next_frame 前进；若前进后
  // 帧不合法，get_next_frame 返回 false，循环结束——不会抓到非法帧。
  do {
    if (depth >= MAX_PANIC_STACK_DEPTH) {
      break;
    }
    panicStack[depth].pc = bt.pc;
    panicStack[depth].sp = bt.sp;
    const uint32_t* spp = (const uint32_t*)bt.sp;
    for (size_t j = 0; j < 8; j++) {
      panicStack[depth].spp[j] = spp[j];
    }
    depth++;
  } while (depth < MAX_PANIC_STACK_DEPTH && bt.next_pc != 0 &&
           esp_backtrace_get_next_frame(&bt));
#endif

  __real_panic_print_backtrace(frame, core);
}
}

namespace HalSystem {

// 把 Xtensa LX7 的异常原因码(exccause)翻译成可读字符串，严格对齐 IDF：
// panic_arch_fill_info() 用 reason[]，panic_soc_fill_info() 对 exccause<=PANIC_RSN_MAX(=7)
// 再用 pseudo_reason[] 覆盖。这样才能和串口 panic 时打印的 reason 完全一致。
static const char* esp32s3_exccause_to_str(uint32_t cause) {
  static const char* pseudo[] = {
      "Unknown reason",        "Unhandled debug exception", "Double exception",
      "Unhandled kernel exception", "Coprocessor exception",
      "Interrupt wdt timeout on CPU0", "Interrupt wdt timeout on CPU1", "Cache error"};
  static const char* reason[] = {
      "IllegalInstruction", "Syscall", "InstructionFetchError", "LoadStoreError",
      "Level1Interrupt", "Alloca", "IntegerDivideByZero", "PCValue",
      "Privileged", "LoadStoreAlignment", "res", "res",
      "InstrPDAddrError", "LoadStorePIFDataError", "InstrPIFAddrError", "LoadStorePIFAddrError",
      "InstTLBMiss", "InstTLBMultiHit", "InstFetchPrivilege", "res",
      "InstrFetchProhibited", "res", "res", "res",
      "LoadStoreTLBMiss", "LoadStoreTLBMultihit", "LoadStorePrivilege", "res",
      "LoadProhibited", "StoreProhibited", "res", "res",
      "Cp0_", "Cp1_", "Cp2_", "Cp3_",
      "Cp4_", "Cp5_", "Cp6_", "Cp7_"};
  if (cause <= 7) {
    return pseudo[cause];
  }
  if (cause < sizeof(reason) / sizeof(reason[0])) {
    return reason[cause];
  }
  return "Unknown";
}

void begin() {
  // This is mostly for the first boot, we need to initialize the panic info and logs to empty state
  // If we reboot from a panic state, we want to keep the panic info until we successfully dump it to the SD card, use
  // `clearPanic()` to clear it after dumping
  if (!isRebootFromPanic()) {
    clearPanic();
  } else {
    // Panic reboot: preserve logs and panic info, but clamp logHead in case the
    // panic occurred before begin() ever ran (e.g. in a static constructor).
    // If logHead was out of range, logMessages is also garbage — clear it so
    // getLastLogs() does not dump corrupt data into the crash report.
    if (sanitizeLogHead()) {
      clearLastLogs();
    }
  }
}

void checkPanic() {
  if (isRebootFromPanic()) {
    auto panicInfo = getPanicInfo(true);
    auto file = Storage.open("/crash_report.txt", O_WRITE | O_CREAT | O_TRUNC);
    if (file) {
      file.write(panicInfo.c_str(), panicInfo.size());
      file.close();
      LOG_INF("SYS", "Dumped panic info to SD card");
    } else {
      LOG_ERR("SYS", "Failed to open crash_report.txt for writing");
    }
  }
}

void clearPanic() {
  panicMessage[0] = '\0';
  for (size_t i = 0; i < MAX_PANIC_STACK_DEPTH; i++) {
    panicStack[i].pc = 0;
    panicStack[i].sp = 0;
  }
  panicExccause = 0;
  panicFaultPc = 0;
  panicFaultAddr = 0;
  clearLastLogs();
}

std::string getPanicInfo(bool full) {
  if (!full) {
    return panicMessage;
  } else {
    std::string info;

    info += "CrossPoint version: " CROSSPOINT_VERSION;
    info += "\n\nPanic reason: " + std::string(panicMessage);
    info += "\n\nLast logs:\n" + getLastLogs();
    info += "\n\nStack memory:\n";

    auto toHex = [](uint32_t value) {
      char buffer[9];
      snprintf(buffer, sizeof(buffer), "%08X", value);
      return std::string(buffer);
    };
    // 兜底：panicMessage 为空(裸 CPU 异常未走 panic_abort)时，用异常帧里抓到的
    // exccause/pc/addr 还原崩溃原因，和串口 panic 打印的 reason 对齐。
    if (panicMessage[0] == '\0' && panicExccause != 0) {
      info += " [from exception frame] " +
              std::string(esp32s3_exccause_to_str(panicExccause)) + " @ PC=0x" +
              toHex(panicFaultPc) + " addr=0x" + toHex(panicFaultAddr);
    }
    for (size_t i = 0; i < MAX_PANIC_STACK_DEPTH; i++) {
      if (panicStack[i].sp == 0 && panicStack[i].pc == 0) {
        break;
      }
      if (panicStack[i].pc != 0) {
        // Xtensa: 真实回溯，打印帧号 + PC + SP，再附 8 个栈顶字
        info += "#" + std::to_string(i) + " PC=0x" + toHex(panicStack[i].pc) +
                " SP=0x" + toHex(panicStack[i].sp) + ": ";
      } else {
        // RISC-V / 旧数据: 仅原始栈转储
        info += "0x" + toHex(panicStack[i].sp) + ": ";
      }
      for (size_t j = 0; j < 8; j++) {
        info += "0x" + toHex(panicStack[i].spp[j]) + " ";
      }
      info += "\n";
    }

    return info;
  }
}

bool isRebootFromPanic() {
  const auto resetReason = esp_reset_reason();
  return resetReason == ESP_RST_PANIC || resetReason == ESP_RST_CPU_LOCKUP;
}

}  // namespace HalSystem
