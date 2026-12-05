#pragma once

#include <cstdint>
#include <string>

namespace HalSystem {
struct StackFrame {
  uint32_t pc;       // 该栈帧的程序计数器(PC)；Xtensa 回溯会填，RISC-V 路径保持 0
  uint32_t sp;       // 该栈帧的栈指针(SP)
  uint32_t spp[8];   // 该栈帧栈顶处的 8 个原始字(辅助判断用)
};

void begin();

// Dump panic info to SD card if necessary
void checkPanic();
void clearPanic();

std::string getPanicInfo(bool full = false);
bool isRebootFromPanic();
}  // namespace HalSystem
