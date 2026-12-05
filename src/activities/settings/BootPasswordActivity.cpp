#include "BootPasswordActivity.h"

#include <GfxRenderer.h>  // GfxRenderer —— fillRectDither/displayBuffer/drawCenteredText/getScreenWidth/getScreenHeight
#include <I18n.h>         // I18N / StrId —— 多语言文案
#include <Logging.h>      // LOG_INF —— 密码设置/清除日志

#include "activities/ActivityManager.h"  // ActivityManager —— finish() 出栈依赖的活动栈
#include "components/UITheme.h"  // UITheme —— GUI 宏(#define GUI UITheme::...getTheme())
#include "fontIds.h"             // UI_12_FONT_ID —— 兜底文本字体

// 数字密码位数(对应弹框中的密码位方框数量)。仿实体机画面默认 2 位；
// 想改成 4 位把这里改为 4 即可(弹框/副标题/码串长度随之自动适配)。
static constexpr int kPasswordDigits = 2;

void BootPasswordActivity::onEnter() {
  Activity::onEnter();
  // 取消 Set/Clear/Back 主菜单选择框: 进入本页直接是数字密码输入界面
  startSetPassword();
  requestUpdate();
}

void BootPasswordActivity::startSetPassword() {
  // 【作用】显示数字密码输入弹框(仿实体机"开机密码"画面)。
  //   Left/Right 在数字 1~9 间选择(默认选中 1)，Confirm 确认当前位并进入下一位；
  //   全部位输完回调 onDigitsEntered(形如 "35" 的码串)；无输入时 Back 取消 → 回设置页。
  // 【入参】标题 = STR_BOOT_PASSWORD("Boot password")；位数 = kPasswordDigits(默认 2)。
  // 【返回值】无。
  numberPad_.show(StrId::STR_BOOT_PASSWORD, kPasswordDigits,
                  [this](const std::string& code) { onDigitsEntered(code); },
                  [this] { finish(); });  // 取消 → 直接回设置页(不改动已存密码)
}

void BootPasswordActivity::onDigitsEntered(const std::string& code) {
  // 【作用】NvsStore::setBootPassword(code) —— 把数字码串(如 "35")写入 NVS 命名空间
  //   crosspt 的 bootpw 键(覆盖式)。BootLockActivity 解锁时仍用全键盘输入该数字串比对，
  //   纯文本比较，格式天然兼容。
  // 【入参】code —— 逐位确认得到的数字码串(长度 = kPasswordDigits)。
  // 【返回值】无。
  NvsStore::instance().setBootPassword(code);
  LOG_INF("BOOTPWD", "Boot password set (%u digits, NVS)", static_cast<unsigned>(code.size()));
  showResult(StrId::STR_BOOT_PASSWORD_SAVED);
}

void BootPasswordActivity::clearPassword() {
  // 作用: NvsStore::clearBootPassword() —— 删除 NVS 中的 bootpw 键, 即禁用开机锁。
  // 【当前无调用点】主菜单选择框取消后, "Clear" 暂时没有入口(进入本页即设密码)。
  //   需要恢复清除能力时两条路: ① SettingsList 里加一个独立的 "Clear Boot Password"
  //   Action；② 数字弹框 show() 时根据 NvsStore::hasBootPassword() 增加一个选项。
  NvsStore::instance().clearBootPassword();
  LOG_INF("BOOTPWD", "Boot password cleared (NVS)");
  showResult(StrId::STR_BOOT_PASSWORD_CLEARED);
}

void BootPasswordActivity::showResult(StrId messageId) {
  showResult_ = true;
  resultMessageId_ = messageId;
  const char* ok = I18N.get(StrId::STR_OK_BUTTON);
  optionPopup_.show(I18N.get(StrId::STR_BOOT_PASSWORD), &ok, 1, 0,
                    [this](int /*idx*/) { finish(); });
}

void BootPasswordActivity::drawBackdrop() {
  // 【作用】画弹框背底: 整屏点画浅灰(50% 黑白交替点阵)。
  //   不调 clearScreen(): 那会刷成纯白(0xFF), 正是"背景全白"的来源。
  //   [2026-10-14 更正] ActivityManager 切换 Activity 已不再清黑屏/强制 GC; 但新 Activity 进入时旧帧缓冲
  //   内容仍在 RAM 里(差分基准), 故这里仍用点画灰整屏覆盖出"非白、非纯黑"的背底, 而非依赖清屏。
  //   每帧重画整屏 → 上一帧弹框被自动覆盖, 弹框切换不会留下残影。
  // 作用: fillRectDither —— 用点画图案填充矩形(覆盖式写入, 不是叠加)。
  renderer.fillRectDither(0, 0, renderer.getScreenWidth(), renderer.getScreenHeight(),
                          Color::LightGray);
}

void BootPasswordActivity::drawButtonHints() {
  // 作用: mappedInput.mapLabels —— 按设备实际按键布局生成 4 个按键提示文案
  //   (Back / Select / Left / Right)。
  const auto labels =
      mappedInput.mapLabels(I18N.get(StrId::STR_BACK), I18N.get(StrId::STR_SELECT),
                            I18N.get(StrId::STR_DIR_LEFT), I18N.get(StrId::STR_DIR_RIGHT));
  // 作用: GUI.drawButtonHints —— 在屏幕底部画按键提示条(与 OptionPopup 弹框一致)。
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void BootPasswordActivity::loop() {
  if (optionPopup_.handleInput(mappedInput, [this] { requestUpdate(); })) return;

  if (numberPad_.handleInput(mappedInput, [this] { requestUpdate(); })) return;

  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    finish();
  }
}

void BootPasswordActivity::render(RenderLock&&) {
  // 每帧: 点画灰背底 → 弹框 → 按键提示 → 推屏(一次刷新)
  if (optionPopup_.isActive()) {
    drawBackdrop();
    // 作用: OptionPopup::render —— 把结果弹框画到当前帧缓冲(不推屏)。
    optionPopup_.render(renderer);
    drawButtonHints();
    renderer.displayBuffer();
    return;
  }

  if (numberPad_.isActive()) {
    drawBackdrop();
    // 作用: NumberPadPopup::render —— 画标题/密码位/提示/数字键(不推屏)。
    numberPad_.render(renderer);
    drawButtonHints();
    renderer.displayBuffer();
    return;
  }

  // 兜底画面(无弹框的瞬态, 如结果弹框刚关闭)
  drawBackdrop();
  if (showResult_) {
    renderer.drawCenteredText(UI_12_FONT_ID, renderer.getScreenHeight() / 2,
                              I18N.get(resultMessageId_), true, EpdFontFamily::BOLD);
  }
  drawButtonHints();
  renderer.displayBuffer();
}
