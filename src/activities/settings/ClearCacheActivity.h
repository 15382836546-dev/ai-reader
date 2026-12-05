#pragma once

#include <functional>

#include "activities/Activity.h"

class ClearCacheActivity final : public Activity {
 public:
  explicit ClearCacheActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("ClearCache", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  bool skipLoopDelay() override { return true; }  // Prevent power-saving mode
  void render(RenderLock&&) override;

 private:
  enum State { CLEARING, SUCCESS, FAILED };

  State state = CLEARING;

  // [2026-09-08] 成功后 toast(Cache Cleared)开始显示的时刻(millis()); loop() 据此停留 ~1.5s 再自动返回。
  unsigned long successAtMs = 0;

  void goBack() { finish(); }

  int clearedCount = 0;
  int failedCount = 0;
  void beginClear();
  void clearCache();
};
