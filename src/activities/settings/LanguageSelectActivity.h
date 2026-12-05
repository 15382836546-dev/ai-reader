#pragma once

#include <GfxRenderer.h>
#include <I18n.h>

#include <functional>

#include "activities/Activity.h"
#include "components/UITheme.h"
#include "util/ButtonNavigator.h"

class MappedInputManager;

/**
 * Activity for selecting UI language
 */
class LanguageSelectActivity final : public Activity {
 public:
  explicit LanguageSelectActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("LanguageSelect", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  void handleSelection();

  void onBack() { finish(); }
  ButtonNavigator buttonNavigator;
  int selectedIndex = 0;

  // [2026-09-10] 用户要求语言选择器只展示 EN / ZH / JP 三项, 其余语言仍在
  //   I18n 模块保留(便于未来扩展), 但不在本设备 UI 出现。
  //   按 ui 显示顺序: 英文、简体中文; cross-point 用户实际使用的也正是这些。
  //   [2026-10-26] 日文选项移除(japanese.yaml 已移出翻译目录 + NOTOSANSJP 字库已删,
  //   省 ~344KB flash), Language 枚举里已无 JP, 不能再引用。
  //   [2026-11-16] 其余 30 个语言 yaml 一并移除, I18n 现只剩 EN/ZH,
  //   枚举与选择器完全一致(EN=0 / ZH=1)。
  //   [2026-12-02] e39p1_jan(日本版)恢复日文选项: 枚举 JP=2 已由 gen_i18n.py 重生成
  //   (japanese.yaml 回到 translations/), 选项列表经 CROSSPOINT_ENABLE_JA 宏门控 ——
  //   仅 e39p1_jan env 定义该宏(列表 EN/ZH/JP 三项); 其余 env 不定义, 保持 EN/ZH
  //   两项与 1.3.6 完全一致(采信闸门见 main.cpp 开机恢复语言处, 与本列表同源门控)。
#if defined(CROSSPOINT_ENABLE_JA)
  static constexpr Language kSupportedLangs[] = {Language::EN, Language::ZH, Language::JP};
#else
  static constexpr Language kSupportedLangs[] = {Language::EN, Language::ZH};
#endif  // CROSSPOINT_ENABLE_JA
  constexpr static uint8_t totalItems = sizeof(kSupportedLangs) / sizeof(kSupportedLangs[0]);
};
