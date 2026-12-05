#pragma once

#include <string>

#include "activities/Activity.h"
#include "components/NumberPadPopup.h"  // 数字密码弹框(与设置页 Boot Password 同 UI/同交互)
#include "components/OptionPopup.h"     // 输错提示弹框(全 App 统一弹框组件)

// 【作用】开机密码锁屏：冷启动(完整开机动画)且 NVS 中已存开机密码时, 由 main.cpp 启动本活动。
//   1) 绘制开机 Logo + 版本号作为背景画面；
//   2) 浮出 NumberPadPopup 数字密码弹框(2026-09-05 起与设置页 Boot Password 完全同款:
//      两列数字键 1~5 / 6~9,0, Left/Right 循环选择默认 1, Confirm 逐位确认)；
//   3) 与 NVS 中保存的密码比对：正确 → 进入主页(等价冷启动默认落点)；错误 → 提示后重新输入；
//      Back 取消(无输入时) → 弹框重开, 不允许绕过开机锁。
//   "继续"语义：输入正确即视为解锁, 后续交由主页(或路由)继续正常使用设备。
class BootLockActivity final : public Activity {
 public:
  explicit BootLockActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("BootLock", renderer, mappedInput) {}
  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  OptionPopup popup_;         // 输错提示弹框(单 OK, 确认后重新输入)
  NumberPadPopup numberPad_;  // 数字密码输入弹框(与设置页同款组件/位数常量)

  void drawSplash(bool push);  // 绘制 Logo + 版本号开机画面(push=false 只画不推屏, 作弹框背景)
  void startInput();           // 弹出数字密码弹框(取消即重开, 锁屏不可绕过)
  void onCodeEntered(const std::string& code);  // 输入完成回调：比对 NVS
  void showWrongPassword();                    // 输错提示, 确认后重新输入
  void drawButtonHints();                      // 底部按键提示(Back/Select/Left/Right)
};
