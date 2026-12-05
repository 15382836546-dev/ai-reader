#pragma once

#include <string>

class OtaUpdater {
  bool updateAvailable = false;
  std::string latestVersion;
  std::string otaUrl;
  size_t otaSize = 0;
  size_t processedSize = 0;
  size_t totalSize = 0;

 public:
  using ProgressCallback = void (*)(void* ctx);

  enum OtaUpdaterError {
    OK = 0,
    NO_UPDATE,
    HTTP_ERROR,
    JSON_PARSE_ERROR,
    UPDATE_OLDER_ERROR,
    INTERNAL_UPDATE_ERROR,
    OOM_ERROR,
  };

  size_t getOtaSize() const { return otaSize; }

  size_t getProcessedSize() const { return processedSize; }

  size_t getTotalSize() const { return totalSize; }

  OtaUpdater() = default;
  bool isUpdateNewer() const;
  const std::string& getLatestVersion() const;
  OtaUpdaterError checkForUpdate();
  OtaUpdaterError installUpdate(ProgressCallback onProgress = nullptr, void* ctx = nullptr);

  // 【作用】把已下载到 SD 卡的固件.bin 直接写入下一个 OTA app 分区(走标准 esp_ota_* 流程),
  //         写完并经 esp_ota_end 校验通过后调用 esp_ota_set_boot_partition 写 otadata, 下次重启即引导新固件。
  //         用于 SystemUpdateActivity: 云查询→下载到 SD→用户确认"立刻更新"→本函数落地刷写(即 esp_ota_write)。
  // 【入参】sdPath     —— SD 上固件路径(如 "/firmware_update.bin");
  //         onProgress —— 每整百分比变化的进度回调(void* ctx 透传, 内部用 getProcessedSize/getTotalSize 取进度);
  //         ctx        —— 回调上下文(可传 OtaUpdater* 以在回调里读进度)。
  // 【返回值】OtaUpdaterError —— OK=成功; 其余见枚举(无 OTA 分区 NO_PARTITION/打开失败/写失败/校验失败等)。
  OtaUpdaterError installFromFile(const char* sdPath, ProgressCallback onProgress = nullptr, void* ctx = nullptr);
};
