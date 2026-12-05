#pragma once
#include <ArduinoJson.h>
#include <PersistableStore.h>

#include <cstdint>
#include <string>

class CrossPointState : public PersistableStore<CrossPointState> {
  CrossPointState() = default;

  friend class PersistableStore<CrossPointState>;

 public:
  static constexpr uint8_t SLEEP_RECENT_COUNT = 16;

  std::string openEpubPath;
  uint16_t recentSleepImages[SLEEP_RECENT_COUNT] = {};  // circular buffer of recent wallpaper indices
  uint8_t recentSleepPos = 0;                           // next write slot
  uint8_t recentSleepFill = 0;                          // valid entries (0..SLEEP_RECENT_COUNT)
  uint8_t readerActivityLoadCount = 0;
  bool lastSleepFromReader = false;
  bool showBootScreen = true;
  // [修复 唤醒回设置 2026-08-04] 深度睡眠是整片复位,活动栈丢失。这里记下"睡前停在哪个
  // 顶层活动"(如 "Settings"/"Home"),QuickResume 唤醒时据此恢复到对应界面而非主页。
  std::string resumeActivity;

  static const char* getFilePath() { return "/.aireader/state.json"; }
  void toJson(JsonDocument& doc) const;
  bool fromJson(JsonVariantConst doc);

  // 【作用】重置为默认值(恢复出厂): 清空当前阅读进度(openEpubPath)、睡前界面记忆(resumeActivity)、
  //        最近休眠壁纸环形缓冲(recentSleepImages/pos/fill)等全部字段。
  //        clear-cache / 恢复出厂时调用, 使内存单例与磁盘 state.json 一致归零, 避免旧进度被后续 saveToFile 写回。
  void reset();

  // Returns true if idx was shown within the last checkCount picks.
  // Walks backwards from the most recently written slot.
  bool isRecentSleep(uint16_t idx, uint8_t checkCount) const;

  void pushRecentSleep(uint16_t idx);
};

// Helper macro to access state
#define APP_STATE CrossPointState::getInstance()
