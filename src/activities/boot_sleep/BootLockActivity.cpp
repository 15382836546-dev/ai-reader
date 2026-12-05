#include "BootLockActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>

#include "NvsStore.h"
#include "activities/ActivityManager.h"  // 全局 activityManager 单例: goHome()
#include "components/UITheme.h"          // GUI 宏(drawButtonHints)
#include "fontIds.h"
#include "images/Logo120.h"  // AI-Reader Logo(开机画面同源)

void BootLockActivity::drawSplash(bool push) {
  // 与 BootActivity 同款：绘制 Logo(版本号已移除, 仅设置界面显示); push=false 时不推屏,
  //   供 render() 把本画面作为弹框【底层背景】使用(弹框/提示画完由调用方一次推屏)。
  // [2026-10-16] 不再强制 Portrait: 跟随系统 Read Ori。Logo120 走 drawImage, 而 GfxRenderer::drawImage
  //   现已在 PortraitInverted 下改走逐像素 drawPixel 路径(同 drawBitmap), 故 Read Ori=Portrait 180 时
  //   开机锁背景 Logo 会整体 180° 翻转, 与 BootActivity 开机画面一致。

  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  renderer.clearScreen();
  renderer.drawImage(Logo120, (pageWidth - 120) / 2, (pageHeight - 120) / 2 - 20, 120, 120);
  // [2026-09-28] 版本号仅在设置界面显示, 开机锁背景不再绘制(与 BootActivity 一致)。
  if (push) renderer.displayBuffer();
}

void BootLockActivity::onEnter() {
  Activity::onEnter();
  drawSplash(true);  // 先完整推一帧 Logo 画面
  startInput();
}

void BootLockActivity::startInput() {
  // 【作用】浮出数字密码弹框(与设置页 Boot Password 同款交互):
  //   Left/Right 在两列数字键间循环选择(默认选中 1), Confirm 逐位确认;
  //   全部位输完回调 onCodeEntered(形如 "35" 的码串)。
  // 【注意】开机锁不允许取消 —— onCancelled 里重新 show(弹框重开),
  //   无输入按 Back 只会刷新弹框, 无法绕过锁屏。
  // 【入参】标题 = STR_ENTER_BOOT_PASSWORD("Enter Boot Password");
  //         位数 = NumberPadPopup::kDefaultDigitCount(与设置页共用同一常量, 两端必然一致)。
  // 【返回值】无。
  numberPad_.show(StrId::STR_ENTER_BOOT_PASSWORD, NumberPadPopup::kDefaultDigitCount,
                  [this](const std::string& code) { onCodeEntered(code); },
                  [this] { startInput(); });  // 取消不允许: 重开弹框
  requestUpdate();
}

void BootLockActivity::onCodeEntered(const std::string& code) {
  // 【作用】与 NVS 中保存的数字码串做纯文本比对。
  //   作用: NvsStore::getBootPassword(stored) —— 读 NVS bootpw 键到 stored(不存在返回 false)。
  // 【入参】code —— 用户逐位输入的数字码串。
  // 【返回值】无(走 unlock / showWrongPassword 两分支)。
  std::string stored;
  if (NvsStore::instance().getBootPassword(stored) && code == stored) {
    LOG_INF("BOOTLOCK", "Boot password accepted -> unlock");
    // 解锁成功：进入主页(等价冷启动后的默认落点)。BootLock 自身被 finish 由 goHome 的 replace 处理。
    activityManager.goHome();
  } else {
    LOG_INF("BOOTLOCK", "Boot password rejected");
    showWrongPassword();
  }
}

void BootLockActivity::showWrongPassword() {
  // 输错提示：单按钮弹窗(OptionPopup, 浮在 Logo 背景上), 确认后重新弹出数字键盘。
  const StrId ok = StrId::STR_OK_BUTTON;
  popup_.show(StrId::STR_BOOT_PASSWORD_WRONG, &ok, 1, 0, [this](int /*idx*/) { startInput(); });
  requestUpdate();
}

void BootLockActivity::drawButtonHints() {
  // 作用: mappedInput.mapLabels —— 按设备实际按键布局生成 4 个按键提示文案
  //   (Back / Select / Left / Right); GUI.drawButtonHints 画在屏幕底部。
  const auto labels =
      mappedInput.mapLabels(I18N.get(StrId::STR_BACK), I18N.get(StrId::STR_SELECT),
                            I18N.get(StrId::STR_DIR_LEFT), I18N.get(StrId::STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void BootLockActivity::loop() {
  if (popup_.handleInput(mappedInput, [this] { requestUpdate(); })) return;

  if (numberPad_.handleInput(mappedInput, [this] { requestUpdate(); })) return;
}

void BootLockActivity::render(RenderLock&&) {
  // 输错提示弹窗激活: Logo 背景画到底层(不推屏), processRender 内部画提示条+弹框+推屏
  if (popup_.isActive()) {
    drawSplash(false);
    popup_.processRender(renderer, mappedInput);
    return;
  }

  // 数字密码弹框激活: Logo 背景 → 数字弹框 → 按键提示 → 一次推屏(无中间黑/白闪)
  if (numberPad_.isActive()) {
    drawSplash(false);
    numberPad_.render(renderer);
    drawButtonHints();
    renderer.displayBuffer();
    return;
  }

  // 兜底(瞬态): 完整 Logo 画面
  drawSplash(true);
}
