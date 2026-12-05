#include "SDCardManager.h"

#include <BoardConfig.h>
#include <driver/gpio.h>
#include <SPI.h>

#include "SdmmcBlockDevice.h"  // no-op unless FREEINK_SD_SDMMC

SDCardManager SDCardManager::instance;

#if FREEINK_SD_SDMMC
SDCardManager::SDCardManager() {}

bool SDCardManager::begin() {
  // Native SDMMC: SdFat can't drive SDIO, so mount a plain FsVolume on the esp-idf
  // SDMMC block device. FsFile from this volume is the same type the SPI path
  // returns, so the public API and consumers are unchanged.
  if (_powerHook) _powerHook();  // board brings up its SD rail (e.g. PMIC) if needed
  // The SD power-enable (sd.powerEnable) is driven by SdmmcBlockDevice itself, which
  // reproduces the OEM's timed HIGH->LOW power-cycle around each mount attempt — do
  // NOT assert it here (holding it HIGH going in breaks that reset sequence).
  if (!_dev) _dev = new freeink::SdmmcBlockDevice();
  if (!_dev->begin(BoardConfig::ACTIVE.sdmmc)) {
    if (Serial) Serial.printf("[%lu] [SD] SDMMC init failed\n", millis());
    initialized = false;
    cachedTotalBytes = 0;
    cachedUsedBytesValid = false;
    return false;
  }
  if (!_vol.begin(_dev)) {
    if (Serial) Serial.printf("[%lu] [SD] SDMMC volume mount failed\n", millis());
    initialized = false;
    cachedTotalBytes = 0;
    cachedUsedBytesValid = false;
    return false;
  }
  if (Serial) Serial.printf("[%lu] [SD] SDMMC card mounted\n", millis());
  initialized = true;
  cachedTotalBytes = static_cast<uint64_t>(vol().clusterCount()) * vol().bytesPerCluster();
  cachedUsedBytesValid = false;
  return initialized;
}
#else
SDCardManager::SDCardManager() : sd() {}

bool SDCardManager::begin() {
  // Profiles whose SD CS is not yet known leave it unassigned so the card stays
  // dormant — bail out before any pin is touched, or SdFat drives "pin 255" and
  // floods the log. (Native-SDMMC boards like the X4 Pro take the #if branch above.)
  if (BoardConfig::ACTIVE.sd.cs < 0) {
    if (Serial) Serial.printf("[%lu] [SD] SD disabled: CS unassigned in the %s profile\n", millis(), BoardConfig::ACTIVE.name);
    initialized = false;
    cachedTotalBytes = 0;
    cachedUsedBytesValid = false;
    return false;
  }

  // Pins/clock come from the runtime-active profile (board-overridable via
  // BoardConfig::ACTIVE.sd.spiHz; 0 = default). Read after device selection.
  const uint8_t SD_CS = BoardConfig::ACTIVE.sd.cs;
  const int8_t SD_SCLK = BoardConfig::ACTIVE.sd.sclk >= 0 ? BoardConfig::ACTIVE.sd.sclk
                                                          : (BoardConfig::ACTIVE.sd.separateSpi ? -1
                                                                                                : BoardConfig::ACTIVE.display.sclk);
  const int8_t SD_MOSI = BoardConfig::ACTIVE.sd.mosi >= 0 ? BoardConfig::ACTIVE.sd.mosi
                                                          : (BoardConfig::ACTIVE.sd.separateSpi ? -1
                                                                                                : BoardConfig::ACTIVE.display.mosi);
  const int8_t SD_MISO = BoardConfig::ACTIVE.sd.miso;
  const uint32_t SPI_FQ = BoardConfig::ACTIVE.sd.spiHz != 0 ? BoardConfig::ACTIVE.sd.spiHz : 40000000;

  if (_powerHook) _powerHook();  // board brings up its SD rail (e.g. PMIC) if needed

  // Boards that gate the SD rail with a plain GPIO (e.g. Sticky's SD_PWR_EN on
  // GPIO10) must power it before probing. Active-high enable + a brief settle.
  // No-op when unassigned, and complements _powerHook for PMIC-gated boards.
  // gpio_hold_dis first: the sleep path holds this pin LOW and the hold survives
  // the deep-sleep wake reset; the HIGH write is a no-op until it is released.
  if (BoardConfig::ACTIVE.sd.powerEnable >= 0) {
    gpio_hold_dis(static_cast<gpio_num_t>(BoardConfig::ACTIVE.sd.powerEnable));
    pinMode(BoardConfig::ACTIVE.sd.powerEnable, OUTPUT);
    // ON level: HIGH for active-high enables, LOW for active-low ones.
    digitalWrite(BoardConfig::ACTIVE.sd.powerEnable, BoardConfig::ACTIVE.sd.powerActiveHigh ? HIGH : LOW);
    delay(10);
  }

  // Shared SPI bus: when the display controller sits on the same SCLK as the SD
  // card (e.g. M5Paper's IT8951 on 14/12/13), deselect it (CS high) before
  // probing the card. SD init runs before the display driver's begin(), so a
  // powered, never-deselected panel can drive the shared MISO and break
  // detection. Harmless when the display is on a separate bus or has no CS pin.
  if (BoardConfig::ACTIVE.display.cs >= 0 && BoardConfig::ACTIVE.display.sclk == SD_SCLK) {
    pinMode(BoardConfig::ACTIVE.display.cs, OUTPUT);
    digitalWrite(BoardConfig::ACTIVE.display.cs, HIGH);
  }

  if (SD_SCLK >= 0 && SD_MOSI >= 0 && SD_MISO >= 0) {
    SPI.begin(SD_SCLK, SD_MISO, SD_MOSI, SD_CS);
  }

  if (!sd.begin(SD_CS, SPI_FQ)) {
    if (Serial)
      Serial.printf("[%lu] [SD] SD card not detected (err=0x%02X data=0x%02X cs=%d sclk=%d miso=%d mosi=%d clk=%luHz)\n",
                    millis(), sd.sdErrorCode(), sd.sdErrorData(), SD_CS, SD_SCLK,
                    SD_MISO, SD_MOSI, (unsigned long)SPI_FQ);
    initialized = false;
    cachedTotalBytes = 0;
    cachedUsedBytesValid = false;
  } else {
    if (Serial) Serial.printf("[%lu] [SD] SD card detected\n", millis());
    initialized = true;
    cachedTotalBytes = static_cast<uint64_t>(vol().clusterCount()) * vol().bytesPerCluster();
    cachedUsedBytesValid = false;
  }

  return initialized;
}
#endif

// [2026-10-29] USB-MSC ("U-disk transfer") helpers — see SDCardManager.h.
// 仅当启用 FREEINK_CAP_USB_MSC 时编译：这些接口引用 FsBlockDeviceInterface
// (依赖 USE_BLOCK_DEVICE_INTERFACE=1)，未启用该能力的板型不应触及。
#if FREEINK_CAP_USB_MSC
FsBlockDeviceInterface* SDCardManager::blockDevice() {
#if FREEINK_SD_SDMMC
  return _dev;   // SdmmcBlockDevice* IS-A FsBlockDeviceInterface*
#else
  return sd.card();  // SdSpiCard* IS-A FsBlockDeviceInterface* (USE_BLOCK_DEVICE_INTERFACE=1)
#endif
}

void SDCardManager::suspendForUsb() {
  // Unmount the FAT volume so the app no longer reads/writes the card. The
  // underlying block device must stay alive for raw USB-MSC sector I/O.
  if (!initialized) return;
#if FREEINK_SD_SDMMC
  // _vol is a plain FsVolume mounted on _dev; FsVolume::end() clears only the
  // volume metadata — _dev (the SDMMC card) keeps running.
  _vol.end();
#else
  // SPI: SdFat IS the FsVolume. Unmount the volume half WITHOUT ending the card
  // (SdFat::end() would call m_card->end() and kill the block device). The
  // qualified call hits FsVolume::end() (base), not the SdFat override.
  sd.FsVolume::end();
#endif
  initialized = false;
  cachedUsedBytesValid = false;
}

bool SDCardManager::resumeFromUsb() {
  // Re-mount the FAT volume on the still-alive card after the USB session ends.
#if FREEINK_SD_SDMMC
  if (!_dev) return false;
  if (!_vol.begin(_dev)) { initialized = false; return false; }
#else
  if (!sd.card()) return false;
  if (!sd.vol()->begin(sd.card())) { initialized = false; return false; }
#endif
  initialized = true;
  cachedTotalBytes = static_cast<uint64_t>(vol().clusterCount()) * vol().bytesPerCluster();
  cachedUsedBytesValid = false;
  return true;
}
#endif  // FREEINK_CAP_USB_MSC

bool SDCardManager::ready() const {
  return initialized;
}

std::vector<String> SDCardManager::listFiles(const char* path, const int maxFiles) {
  std::vector<String> ret;
  if (!initialized) {
    if (Serial) Serial.printf("[%lu] [SD] not initialized, returning empty list\n", millis());
    return ret;
  }

  auto root = vol().open(path);
  if (!root) {
    if (Serial) Serial.printf("[%lu] [SD] Failed to open directory\n", millis());
    return ret;
  }
  if (!root.isDirectory()) {
    if (Serial) Serial.printf("[%lu] [SD] Path is not a directory\n", millis());
    root.close();
    return ret;
  }

  int count = 0;
  char name[128];
  for (auto f = root.openNextFile(); f && count < maxFiles; f = root.openNextFile()) {
    if (f.isDirectory()) {
      f.close();
      continue;
    }
    f.getName(name, sizeof(name));
    ret.emplace_back(name);
    f.close();
    count++;
  }
  root.close();
  return ret;
}

String SDCardManager::readFile(const char* path) {
  if (!initialized) {
    if (Serial) Serial.printf("[%lu] [SD] not initialized; cannot read file\n", millis());
    return {""};
  }

  FsFile f;
  if (!openFileForRead("SD", path, f)) {
    return {""};
  }

  String content = "";
  constexpr size_t maxSize = 50000;  // Limit to 50KB
  size_t readSize = 0;
  while (f.available() && readSize < maxSize) {
    const char c = static_cast<char>(f.read());
    content += c;
    readSize++;
  }
  f.close();
  return content;
}

bool SDCardManager::readFileToStream(const char* path, Print& out, const size_t chunkSize) {
  if (!initialized) {
    if (Serial) Serial.println("SDCardManager: not initialized; cannot read file");
    return false;
  }

  FsFile f;
  if (!openFileForRead("SD", path, f)) {
    return false;
  }

  constexpr size_t localBufSize = 256;
  uint8_t buf[localBufSize];
  const size_t toRead = (chunkSize == 0) ? localBufSize : (chunkSize < localBufSize ? chunkSize : localBufSize);

  while (f.available()) {
    const int r = f.read(buf, toRead);
    if (r > 0) {
      out.write(buf, static_cast<size_t>(r));
    } else {
      break;
    }
  }

  f.close();
  return true;
}

size_t SDCardManager::readFileToBuffer(const char* path, char* buffer, const size_t bufferSize, const size_t maxBytes) {
  if (!buffer || bufferSize == 0)
    return 0;
  if (!initialized) {
    if (Serial) Serial.println("SDCardManager: not initialized; cannot read file");
    buffer[0] = '\0';
    return 0;
  }

  FsFile f;
  if (!openFileForRead("SD", path, f)) {
    buffer[0] = '\0';
    return 0;
  }

  const size_t maxToRead = (maxBytes == 0) ? (bufferSize - 1) : min(maxBytes, bufferSize - 1);
  size_t total = 0;

  while (f.available() && total < maxToRead) {
    constexpr size_t chunk = 64;
    const size_t want = maxToRead - total;
    const size_t readLen = (want < chunk) ? want : chunk;
    const int r = f.read(buffer + total, readLen);
    if (r > 0) {
      total += static_cast<size_t>(r);
    } else {
      break;
    }
  }

  buffer[total] = '\0';
  f.close();
  return total;
}

bool SDCardManager::writeFile(const char* path, const String& content) {
  if (!initialized) {
    if (Serial) Serial.println("SDCardManager: not initialized; cannot write file");
    return false;
  }

  if (vol().exists(path)) {
    vol().remove(path);
  }

  FsFile f;
  if (!openFileForWrite("SD", path, f)) {
    if (Serial) Serial.printf("Failed to open file for write: %s\n", path);
    return false;
  }

  const size_t written = f.print(content);
  f.close();
  return written == content.length();
}

bool SDCardManager::ensureDirectoryExists(const char* path) {
  if (!initialized) {
    if (Serial) Serial.println("SDCardManager: not initialized; cannot create directory");
    return false;
  }

  if (vol().exists(path)) {
    FsFile dir = vol().open(path);
    if (dir && dir.isDirectory()) {
      dir.close();
      return true;
    }
    dir.close();
  }

  if (vol().mkdir(path)) {
    return true;
  }
  if (Serial) Serial.printf("Failed to create directory: %s\n", path);
  return false;
}

bool SDCardManager::openFileForRead(const char* moduleName, const char* path, FsFile& file) {
  if (!vol().exists(path)) {
    if (Serial) Serial.printf("[%lu] [%s] File does not exist: %s\n", millis(), moduleName, path);
    return false;
  }

  file = vol().open(path, O_RDONLY);
  if (!file) {
    if (Serial) Serial.printf("[%lu] [%s] Failed to open file for reading: %s\n", millis(), moduleName, path);
    return false;
  }
  return true;
}

bool SDCardManager::openFileForRead(const char* moduleName, const std::string& path, FsFile& file) {
  return openFileForRead(moduleName, path.c_str(), file);
}

bool SDCardManager::openFileForRead(const char* moduleName, const String& path, FsFile& file) {
  return openFileForRead(moduleName, path.c_str(), file);
}

bool SDCardManager::openFileForWrite(const char* moduleName, const char* path, FsFile& file) {
  file = vol().open(path, O_RDWR | O_CREAT | O_TRUNC);
  if (!file) {
    if (Serial) Serial.printf("[%lu] [%s] Failed to open file for writing: %s\n", millis(), moduleName, path);
    return false;
  }
  return true;
}

bool SDCardManager::openFileForWrite(const char* moduleName, const std::string& path, FsFile& file) {
  return openFileForWrite(moduleName, path.c_str(), file);
}

bool SDCardManager::openFileForWrite(const char* moduleName, const String& path, FsFile& file) {
  return openFileForWrite(moduleName, path.c_str(), file);
}

uint64_t SDCardManager::sdTotalBytes() const { return cachedTotalBytes; }

uint64_t SDCardManager::sdUsedBytes() {
  if (!initialized) return 0;
  const uint32_t now = millis();
  if (!cachedUsedBytesValid || (now - cachedUsedBytesAt) >= USED_BYTES_CACHE_TTL_MS) {
    const int32_t freeClusters = vol().freeClusterCount();
    const uint64_t clusterCount = vol().clusterCount();
    if (freeClusters < 0) {
      cachedUsedBytes = 0;
    } else {
      const uint64_t cappedFree = (static_cast<uint64_t>(freeClusters) > clusterCount)
                                      ? clusterCount
                                      : static_cast<uint64_t>(freeClusters);
      cachedUsedBytes = (clusterCount - cappedFree) * vol().bytesPerCluster();
    }
    cachedUsedBytesValid = true;
    cachedUsedBytesAt = now;
  }
  return cachedUsedBytes;
}

// [2026-11-10 LFN 安全删除] 匿名 helper: 按【已打开句柄】递归删除目录全部内容。
// 【为什么不用名字重建路径】USE_UTF8_LONG_NAMES=0(SdFatConfig.h:281, 工程未覆盖)时
//   FatFile::getName 走 getName7, 对所有 >=0x7F 的 LFN 字符替换成 '?'(FatName.cpp:87)
//   —— 中文文件名经 getName 重建的路径必然失配, vol().remove(失配路径) 必失败。
//   这正是恢复出厂删不掉 /.aireader/bookmarks(书签 json 文件名含中文书名,
//   如 simon_大话数据结构-45a7_….json)的根因; ASCII 名目录(epub_/fontadv)不受影响。
//   本函数全程按句柄操作, 与文件名完全无关(乱码 LFN/正常 LFN/SFN 通吃)。
// 【oflag 双轨】文件: FatFile::remove() 要求句柄可写(FatFileLFN.cpp:516 isWritable
//   检查), 故先试 O_RDWR; 子目录: FatFile.cpp:580-584 禁止写方式打开(isSubDir
//   检查直接 fail), O_RDWR 会 open 失败 → 目录读位置回退一个条目后用 O_RDONLY
//   重开(目录的 rmdir 内部自补 FILE_FLAG_WRITE, FatFile.cpp:1083-1084, 只读句柄可删)。
// 【LFN 无孤儿】FatFile::remove() 按句柄删除时连带清掉前导 LFN 条目链
//   (FatFileLFN.cpp:545-558 按 checksum 校验逐条标记删除), 不留孤儿条目。
// 【作用】递归删除 dir 的全部子条目(文件/子目录), 但不删 dir 本身。
// 【入参】dir —— 已打开的目录句柄(O_RDONLY 即可); depth —— 递归深度(防御性限深)。
// 【返回值】true = 全部子条目删除成功; false = 至少一个失败(尽力而为, 不中断兄弟条目)。
static bool sdRemoveDirChildren(FsFile& dir, int depth) {
  if (depth > 32) return false;  // 防御: FAT 目录链异常时防栈爆
  bool ok = true;
  while (true) {
    const uint64_t rewindPos = dir.curPosition();  // 作用: 目录内字节偏移(下一待读条目), open 失败回退用
    // 作用: openNextFile(O_RDWR) —— 以写方式打开下一目录条目(文件走这条线,
    //   因为 FatFile::remove() 要求 isWritable); 自动跳过 LFN/卷标条目。
    FsFile file = dir.openNextFile(O_RDWR);
    if (!file) {
      // open 失败有两种可能: 真 EOF, 或"子目录/只读属性文件不允许写打开"
      // (FatFile.cpp:580-584)。读位置回退后用 O_RDONLY 重开同一条目来区分。
      // 作用: seekSet(rewindPos) —— 目录读位置回退到本条目开头。
      if (!dir.seekSet(rewindPos)) return false;
      // 作用: openNextFile(O_RDONLY) —— 只读方式重开(子目录只有这条路)。
      file = dir.openNextFile(O_RDONLY);
      if (!file) break;  // 真 EOF, 目录已遍历完
      if (file.isDirectory()) {
        // 子目录: 递归清空内容 + 按句柄删除自身。
        const bool kidsOk = sdRemoveDirChildren(file, depth + 1);
        // 作用: FsFile::rmdir() —— 删除已空的子目录条目(内部自补写标志, 免名字)。
        const bool selfOk = file.rmdir();
        if (!kidsOk || !selfOk) {
          ok = false;
          char name[128];
          file.getName(name, sizeof(name));  // 仅日志展示用(非 ASCII 显示 '?', 不参与删除)
          if (Serial) Serial.printf("[SD] removeDir: failed to remove subdir '%s' (kids=%d self=%d)\n", name, kidsOk, selfOk);
        }
      } else {
        // 只读属性文件: O_RDWR 打不开且无可靠名字可重建 → 本实现删不掉, 记失败继续。
        ok = false;
        char name[128];
        file.getName(name, sizeof(name));
        if (Serial) Serial.printf("[SD] removeDir: read-only file '%s' cannot be removed by handle\n", name);
      }
      file.close();
      continue;
    }
    if (file.isDirectory()) {
      // 理论不可达(FatFile.cpp:580 禁止目录写打开), 防御分支: 与子目录同款处理。
      const bool kidsOk = sdRemoveDirChildren(file, depth + 1);
      const bool selfOk = file.rmdir();
      if (!kidsOk || !selfOk) {
        ok = false;
        char name[128];
        file.getName(name, sizeof(name));
        if (Serial) Serial.printf("[SD] removeDir: failed to remove subdir '%s' (kids=%d self=%d)\n", name, kidsOk, selfOk);
      }
    } else {
      // 作用: FsFile::remove() —— 按句柄删除文件(免名字, LFN 条目链连带清理)。
      if (!file.remove()) {
        ok = false;
        char name[128];
        file.getName(name, sizeof(name));
        if (Serial) Serial.printf("[SD] removeDir: failed to remove file '%s'\n", name);
      }
    }
    file.close();
  }
  return ok;
}

bool SDCardManager::removeDir(const char* path) {
  // [2026-11-10 LFN 安全重写] 旧实现: file.getName 重建子条目全路径再 vol().remove ——
  //   getName7 把非 ASCII 字符替换成 '?'(见 sdRemoveDirChildren 注), 含中文文件名的
  //   目录(如 /.aireader/bookmarks)删除必失败且中途 return false 连兄弟条目都不再试。
  //   新实现: 打开目录句柄 → sdRemoveDirChildren 按句柄递归清空(全程免名字) →
  //   最后 vol().rmdir(path) 删目录本身(path 由调用方传入, 不经 getName, 可靠)。
  FsFile dir = vol().open(path);
  if (!dir) {
    if (Serial) Serial.printf("[SD] removeDir: cannot open '%s'\n", path);
    return false;
  }
  if (!dir.isDirectory()) {
    dir.close();
    if (Serial) Serial.printf("[SD] removeDir: '%s' is not a directory\n", path);
    return false;
  }

  const bool kidsOk = sdRemoveDirChildren(dir, 0);
  dir.close();

  // 作用: FsVolume::rmdir(path) —— 目录已空时删除目录条目本身。
  const bool selfOk = vol().rmdir(path);
  if (!selfOk) {
    if (Serial) Serial.printf("[SD] removeDir: rmdir('%s') failed\n", path);
  }
  return kidsOk && selfOk;
}
