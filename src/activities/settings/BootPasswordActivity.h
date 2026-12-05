#pragma once

#include <I18n.h>  // StrId —— 结果消息文案 id

#include "activities/Activity.h"        // Activity 基类(onEnter/loop/render/finish/requestUpdate)
#include "components/NumberPadPopup.h"  // NumberPadPopup —— 数字密码输入弹框(1~9, Left/Right 选择)
#include "components/OptionPopup.h"     // OptionPopup —— 结果提示弹框(全 App 统一弹框组件)
#include "NvsStore.h"                   // NvsStore —— 开机密码持久化(NVS bootpw 键)

// 【作用】设置设备开机密码(纯数字码, 每位 1~9, 存于 NVS)。
//   空即未设置(禁用)；设置后冷启动由 BootLockActivity 读取 NVS 密码决定是否锁屏。
//   流程(本版取消主菜单选择框): 进入本页即直接显示数字密码弹框
//   (NumberPadPopup, 仿实体机"开机密码"画面: left/right 选 1~9, 默认选中 1,
//   Confirm 逐位确认; 无输入时 Back 取消并回设置页) → 存 NVS → 结果弹框 → 回设置页。
//   弹框背底为整屏点画灰(非全白), 每帧重画, 弹框切换也不会留下残影。
class BootPasswordActivity final : public Activity {
 public:
  explicit BootPasswordActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("BootPassword", renderer, mappedInput) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  OptionPopup optionPopup_;   // 结果提示弹框(保存/清除成功)
  NumberPadPopup numberPad_;  // 数字密码输入弹框(进入本页即显示)
  bool showResult_ = false;
  StrId resultMessageId_ = StrId::STR_BOOT_PASSWORD_SAVED;

  void startSetPassword();
  void onDigitsEntered(const std::string& code);
  void clearPassword();
  void showResult(StrId messageId);
  void drawBackdrop();     // 弹框背底: 整屏点画灰(既非全白也非纯黑)
  void drawButtonHints();  // 底部按键提示(Back/Select/Left/Right)
};
