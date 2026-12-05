#include "FeatureCode.h"

// ============================================================
// 本文件引入的头文件及其提供的【宏 / 类型 / 函数】
//   <HalStorage.h>  —— Storage(=HalStorage::getInstance) / HalFile: 打开书文件、读前 1KB、取文件大小
//   <Logging.h>     —— LOG_ERR(printf 宏, 需 const char*): 打开/读取失败时记录
//   <esp_rom_crc.h> —— esp_rom_crc32_le(初始值=UINT32_MAX, 数据, 长度): ESP ROM 硬件 CRC32, 亚毫秒
//   <stdio.h>       —— snprintf: 把 CRC 数值格式化为 8 位 hex 字符串
//   <string.h>      —— memset: 栈缓冲清零
// ============================================================

#include <HalStorage.h>
#include <Logging.h>
#include <esp_rom_crc.h>
#include <stdio.h>
#include <string.h>

namespace FeatureCode {

std::string computeFileFeatureCode(const std::string& path) {
  HalFile f;
  // 作用: Storage.openFileForRead("Feat", path, f) —— 以只读方式打开书籍文件; 失败(坏路径/不存在)返回 false。
  if (!Storage.openFileForRead("Feat", path.c_str(), f) || !f.isOpen()) {
    LOG_ERR("FEAT", "open failed: %s", path.c_str());
    return "";
  }

  // 作用: f.fileSize64() —— 取文件总字节数(uint64_t); 混入 CRC 使"前 1KB 相同但整体大小不同"的文件也能区分。
  const uint64_t fileSize = f.fileSize64();

  // 读前 1KB 采样(文件不足 1KB 则读实际大小): 小栈缓冲, 不占堆。
  uint8_t buf[1024];
  memset(buf, 0, sizeof(buf));
  // 作用: f.read(buf, count) —— 从当前位置(0)读最多 count 字节, 返回实际读到的字节数(int, -1=错误)。
  const int n = static_cast<int>(f.read(buf, sizeof(buf)));
  f.close();
  if (n <= 0) {
    LOG_ERR("FEAT", "read 0 bytes: %s", path.c_str());
    return "";
  }

  // 作用: esp_rom_crc32_le(UINT32_MAX, data, len) —— 对前 n 字节采样算 CRC32(初始值 0xFFFFFFFF)。
  //   例: "hello" 文件(n=5) → crc = 0x3610a686(示意, 实际随内容变)。
  uint32_t crc = esp_rom_crc32_le(UINT32_MAX, buf, static_cast<uint32_t>(n));
  // 把文件大小(8 字节, 小端)再喂一轮 CRC, 让"前 1KB 一致但大小不同"的文件也得到不同码。
  crc = esp_rom_crc32_le(crc, reinterpret_cast<const uint8_t*>(&fileSize), sizeof(fileSize));

  // 转 8 位 hex(小写, 形如 "a1b2c3d4")。
  char hex[9];
  snprintf(hex, sizeof(hex), "%08x", crc);
  return std::string(hex);
}

}  // namespace FeatureCode
