#pragma once

#include <I18n.h>  // I18N / StrId —— show() 从多语言表取标题文案

#include <algorithm>  // std::min/std::max —— 数字键尺寸上限/弹框宽度取大
#include <cstdio>     // snprintf —— 副标题 "Digit N of M" 的格式化
#include <functional> // std::function —— 全部输入完成/取消回调
#include <string>     // std::string —— 标题缓存与最终数字码串(如 "35")
#include <vector>     // std::vector —— 键位/密码位矩形缓存、已输入数字序列

#include "GfxRenderer.h"         // GfxRenderer(drawRoundedRect / fillRoundedRect / drawText /
                                 //   drawCenteredText / getLineHeight / getScreenWidth /
                                 //   getScreenHeight) / Rect / Color / EpdFontFamily
#include "MappedInputManager.h"  // MappedInputManager(Button / wasPressed / wasScreenTouchDown /
                                 //   wasScreenTapped / getRenderer)
#include "components/UITheme.h"  // UITheme::getMetrics() —— 弹框内边距/屏幕边距/圆角/分隔线等主题参数
#include "fontIds.h"             // UI_12_FONT_ID / UI_12_FONT_ID —— 提示行与标题/副标题字体

// 【作用】数字密码输入弹框（仿实体机"开机密码"画面）：
//   - 顶部标题 + 分隔线（与 OptionPopup 同款弹框描边，视觉统一）；
//   - 副标题提示当前输入第几位（"Digit N of M"）；
//   - 中部 M 个密码位方框，已输入位显示数字，当前位加粗描边；
//   - 提示行 "Use the 4 front buttons"；
//   - 底部数字键【两行】布局（2026-09-05 用户定稿）：上排 1,2,3,4,5，
//     下排 6,7,8,9,0（比初版多一个 0）；每行 5 键 + 行间隙作为整体在弹框内居中。
//     Left/Right 键按"上排从左到右 → 下排从左到右"的行优先顺序循环选择（默认选中 1），
//     Confirm 确认当前位并进入下一位，全部位输完后回调 onComplete(数字码串)；
//     Back 在已有输入时退一位(退格)，无输入时取消并回调 onCancelled。
//   - 绘制由宿主 Activity 编排（本类只提供 render() 画到当前帧缓冲，不主动推屏），
//     因此"画背景层 → 画弹框 → displayBuffer"由调用方一次完成，
//     设置页内弹出时背景即设置列表（与 Power off Screen 同路径，非全白）。
class NumberPadPopup {
 public:
  static constexpr int kKeyCount = 10;          // 数字键总数(1~9 + 0)
  static constexpr int kKeyCols = 5;            // 数字键每行键数(5 列 → 每行 1 个完整数字段)
  static constexpr int kKeyRows = 2;            // 数字键行数(上排 1~5 / 下排 6,7,8,9,0)
  static constexpr int kDefaultDigitCount = 2;  // 默认密码位数(设置页/开机锁屏共用, 改这里两端同步)

  // 【作用】取第 i 个键(i=0..kKeyCount-1)的数字标签（遍历顺序 = Left/Right 选择顺序）：
  //   i 0..4 → 上排从左到右 1,2,3,4,5；i 5..8 → 下排从左到右 6,7,8,9；i 9 → 下排末位 0。
  //   用 constexpr 函数而非 static constexpr 数组成员, 避免 C++14 之前的 ODR 链接问题。
  // 【入参】i —— 键序号(0 起)。
  // 【返回值】该键代表的数字(0~9)。
  static constexpr int digitLabel(int i) { return i < 9 ? i + 1 : 0; }

  // 【作用】显示弹框并重置输入状态。
  // 【入参】titleId —— 弹框标题的多语言文案 id（如 STR_BOOT_PASSWORD）；
  //         digitCount —— 密码位数（密码位方框数量，>=1）；
  //         onComplete —— 全部位输入完成后的回调，参数为形如 "35" 的数字码串；
  //         onCancelled —— 用户在无任何输入时按 Back 取消的回调（可为空）。
  // 【返回值】无。
  void show(StrId titleId, int digitCount, std::function<void(const std::string&)> onComplete,
            std::function<void()> onCancelled = nullptr) {
    title_ = I18N.get(titleId);  // 作用: 从多语言表取标题字符串(extern I18N, I18n.h 提供)
    digitCount_ = digitCount > 0 ? digitCount : 1;
    digits_.clear();
    selectedIndex_ = 0;  // 默认选中数字 1(键序号 0)
    onComplete_ = std::move(onComplete);
    onCancelled_ = std::move(onCancelled);
    layoutValid_ = false;
    active_ = true;
  }

  bool isActive() const { return active_; }

  // 【作用】消费本帧按键/触摸输入（模态：激活时吞掉所有按键）。
  //   Left/Right —— 选中键按"上排左→右, 下排左→右"的行优先顺序循环移动（默认数字 1）；
  //   Confirm —— 确认当前选中数字写入下一位；输完最后一位时置 inactive 并触发 onComplete；
  //   Back —— 有已输入位时退一位，否则置 inactive 并触发 onCancelled；
  //   触摸按下数字键 —— 仅选中；触摸点击数字键 —— 选中并立即确认（与 OptionPopup 同语义）。
  // 【入参】input —— 按键/触摸管理器；requestUpdate —— 状态变化后请求重绘的回调。
  // 【返回值】true = 弹框已激活并消费了本次输入；false = 弹框未激活（调用方继续正常处理）。
  bool handleInput(MappedInputManager& input, const std::function<void()>& requestUpdate) {
    if (!active_) return false;

    int tx = 0;
    int ty = 0;
    if (input.wasScreenTouchDown(tx, ty)) {
      // 作用: 手指按下(水平触发)。命中数字键则仅切换选中, 不确认(与 OptionPopup 交互一致)。
      const Layout& lay = getLayout(input.getRenderer());
      for (int i = 0; i < kKeyCount; ++i) {
        if (contains(lay.keys[i], tx, ty)) {
          if (selectedIndex_ != i) {
            selectedIndex_ = i;
            requestUpdate();
          }
          break;
        }
      }
      return true;
    }
    if (input.wasScreenTapped(tx, ty)) {
      // 作用: 检测"按下后抬起"的点击。命中数字键则选中并立即确认该位。
      const Layout& lay = getLayout(input.getRenderer());
      for (int i = 0; i < kKeyCount; ++i) {
        if (contains(lay.keys[i], tx, ty)) {
          selectedIndex_ = i;
          commitDigit(requestUpdate);
          return true;
        }
      }
      return true;  // 点弹框内其它区域/弹框外均不关闭(密码输入半途不允许误触丢失)
    }

    if (input.wasPressed(MappedInputManager::Button::Left)) {
      selectedIndex_ = selectedIndex_ > 0 ? selectedIndex_ - 1 : kKeyCount - 1;  // 循环左移
      requestUpdate();
      return true;
    }
    if (input.wasPressed(MappedInputManager::Button::Right)) {
      selectedIndex_ = selectedIndex_ < kKeyCount - 1 ? selectedIndex_ + 1 : 0;  // 循环右移
      requestUpdate();
      return true;
    }
    if (input.wasPressed(MappedInputManager::Button::Confirm)) {
      commitDigit(requestUpdate);
      return true;
    }
    if (input.wasPressed(MappedInputManager::Button::Back)) {
      if (!digits_.empty()) {
        digits_.pop_back();  // 退格: 回退到上一位重新输入
      } else {
        // 无任何输入时 Back = 取消设置
        active_ = false;
        layoutValid_ = false;
        if (onCancelled_) onCancelled_();
      }
      requestUpdate();
      return true;
    }
    return true;  // 模态: 其余按键一并吞掉
  }

  // 【作用】把弹框整体画到当前帧缓冲（不推屏，由宿主 Activity 统一 displayBuffer）。
  //   弹框描边与标题/分隔线样式与 BaseTheme::drawOptionPopup 保持一致（三重圆角描边）。
  // 【入参】renderer —— 画布（只读绘制接口）。
  // 【返回值】无。
  void render(const GfxRenderer& renderer) const {
    if (!active_) return;
    const Layout& lay = getLayout(renderer);
    const auto& metrics = UITheme::getInstance().getMetrics();

    const int ft = metrics.popupFrameThickness;  // 弹框外描边厚度(Lyra 主题 = 2px)
    const int radius = metrics.popupCornerRadius;
    const int inner = metrics.optionPopupInnerPadding;
    const int keyRadius = metrics.optionPopupSelectionRadius;

    // 弹框底(与 BaseTheme::drawOptionPopup 同款三重 fillRoundedRect 描边):
    // 作用: 白色外圈 → 黑色框体 → 白色内芯, 叠出 2px 圆角描边效果。
    renderer.fillRoundedRect(lay.dialog.x - ft, lay.dialog.y - ft, lay.dialog.width + ft * 2,
                             lay.dialog.height + ft * 2, radius + ft, Color::White);
    renderer.fillRoundedRect(lay.dialog.x, lay.dialog.y, lay.dialog.width, lay.dialog.height, radius,
                             Color::Black);
    renderer.fillRoundedRect(lay.dialog.x + ft, lay.dialog.y + ft, lay.dialog.width - ft * 2,
                             lay.dialog.height - ft * 2, radius - ft > 0 ? radius - ft : 0,
                             Color::White);

    // 标题(如 "Boot password")
    renderer.drawCenteredText(UI_12_FONT_ID, lay.titleY, title_.c_str(), true, EpdFontFamily::BOLD);

    // 标题下分隔线(主题开关, 与 OptionPopup 一致)
    if (metrics.optionPopupTitleSeparator) {
      const int sepY = lay.titleY + renderer.getLineHeight(UI_12_FONT_ID) +
                       metrics.optionPopupTitleGap / 2;
      // 作用: drawLine —— 画 1px 水平分隔线(state=true 即黑色)。
      renderer.drawLine(lay.dialog.x + inner, sepY, lay.dialog.x + lay.dialog.width - inner, sepY,
                        true);
    }

    // 副标题: 当前输入到第几位(如 "Digit 1 of 2")。格式串走 i18n, 占位符 %u 顺序与英文一致。
    char subTitle[24];
    snprintf(subTitle, sizeof(subTitle), I18N.get(StrId::STR_PIN_DIGIT_OF),
             static_cast<unsigned>(digits_.size()) + 1, static_cast<unsigned>(digitCount_));
    renderer.drawCenteredText(UI_12_FONT_ID, lay.subTitleY, subTitle, true, EpdFontFamily::REGULAR);

    // 密码位方框: 已填位显示数字, 当前位加粗描边, 其余细描边
    const int slotLine = 1;
    const int curLine = 3;  // 当前输入位的加粗描边宽度
    for (int i = 0; i < digitCount_; ++i) {
      const Rect& slot = lay.slots[i];
      const bool filled = i < static_cast<int>(digits_.size());
      const bool current = i == static_cast<int>(digits_.size());
      // 作用: drawRoundedRect —— 画圆角矩形描边(lineWidth 控制线宽, state=true 黑色)。
      renderer.drawRoundedRect(slot.x, slot.y, slot.width, slot.height,
                               current ? curLine : slotLine, keyRadius, true);
      if (filled) {
        const char digitStr[2] = {static_cast<char>('0' + digits_[i]), '\0'};
        const int textW = renderer.getTextWidth(UI_12_FONT_ID, digitStr, EpdFontFamily::REGULAR);
        const int lineH = renderer.getLineHeight(UI_12_FONT_ID);
        renderer.drawText(UI_12_FONT_ID, slot.x + (slot.width - textW) / 2,
                          slot.y + (slot.height - lineH) / 2, digitStr, true,
                          EpdFontFamily::REGULAR);
      }
    }

    // 提示行(走 i18n, 不再硬编码英文)
    renderer.drawCenteredText(UI_12_FONT_ID, lay.hintY, I18N.get(StrId::STR_PIN_USE_FRONT_BUTTONS), true,
                              EpdFontFamily::REGULAR);

    // 数字键两行布局: 选中键黑底白字(反色), 未选中键白底黑描边
    for (int i = 0; i < kKeyCount; ++i) {
      const Rect& key = lay.keys[i];
      const bool selected = (i == selectedIndex_);
      if (selected) {
        renderer.fillRoundedRect(key.x, key.y, key.width, key.height, keyRadius, Color::Black);
      } else {
        renderer.drawRoundedRect(key.x, key.y, key.width, key.height, slotLine, keyRadius, true);
      }
      const char digitStr[2] = {static_cast<char>('0' + digitLabel(i)), '\0'};
      const int textW = renderer.getTextWidth(UI_12_FONT_ID, digitStr, EpdFontFamily::REGULAR);
      const int lineH = renderer.getLineHeight(UI_12_FONT_ID);
      renderer.drawText(UI_12_FONT_ID, key.x + (key.width - textW) / 2,
                        key.y + (key.height - lineH) / 2, digitStr, !selected,
                        EpdFontFamily::REGULAR);
    }
  }

 private:
  // 弹框内部几何(每帧缓存, show() 时失效; 布局与触摸命中共用)
  struct Layout {
    Rect dialog{0, 0, 0, 0};  // 弹框整体矩形
    int titleY = 0;           // 标题行顶 y
    int subTitleY = 0;        // 副标题行顶 y
    int hintY = 0;            // 提示行顶 y
    std::vector<Rect> slots;  // 密码位方框(digitCount_ 个)
    std::vector<Rect> keys;   // 数字键(kKeyCount 个, 两行 x 五列)
  };

  // 【作用】计算/取回弹框布局缓存。文本测量开销大且触摸按下是水平触发，
  //   故 show() 后首次用到时算一次并缓存。
  //   数字键布局: 两行【上排 1,2,3,4,5 / 下排 6,7,8,9,0】每行 5 键横向排列,
  //   两行 + 行间隙(keyRowGap)作为整体在弹框内容区内水平居中(2026-09-05 用户定稿)。
  // 【入参】renderer —— 用于测量字体行高与屏幕尺寸。
  // 【返回值】布局缓存(只读引用)。
  const Layout& getLayout(const GfxRenderer& renderer) const {
    if (layoutValid_) return layout_;

    const auto& metrics = UITheme::getInstance().getMetrics();
    const int pageW = renderer.getScreenWidth();
    const int pageH = renderer.getScreenHeight();
    const int inner = metrics.optionPopupInnerPadding;
    const int margin = metrics.optionPopupDialogSideMargin;

    // 两行键尺寸: 每行 kKeyCols 个键 + 键间隙, 再加上弹框内边距与屏幕边距后不溢出屏宽
    const int keyColGap = 8;   // 行内相邻数字键的水平间隙
    const int keyRowGap = 10;  // 上下两排之间的垂直间隙(用户要求"两行之间有间隙")
    int keySize = (pageW - margin * 2 - inner * 2 - (kKeyCols - 1) * keyColGap) / kKeyCols;
    keySize = std::min(keySize, 56);  // 上限: 过大的屏不让键无限变大
    if (keySize < 28) keySize = 28;   // 下限兜底: 极窄屏保证可点(可能轻微溢出边距)

    const int keysBlockW = kKeyCols * keySize + (kKeyCols - 1) * keyColGap;
    const int keysBlockH = kKeyRows * keySize + (kKeyRows - 1) * keyRowGap;

    const int slotSize = keySize - 4;  // 密码位方框略小于数字键, 保证多位时不撑宽弹框
    const int slotGap = 16;            // 密码位之间的间隔
    const int slotRowW = digitCount_ * slotSize + (digitCount_ - 1) * slotGap;

    const int titleLH = renderer.getLineHeight(UI_12_FONT_ID);
    const int hintLH = renderer.getLineHeight(UI_12_FONT_ID);
    const int vGap = 12;  // 各区块之间的垂直间距

    const int contentH = titleLH + metrics.optionPopupTitleGap + titleLH + vGap + slotSize + vGap +
                         hintLH + vGap + keysBlockH;
    // 弹框宽度取"数字键块"与"密码位行"的较大者, 保证多位密码时方框不溢出
    const int dialogW = std::max(keysBlockW, slotRowW) + inner * 2;
    const int dialogX = (pageW - dialogW) / 2;
    const int dialogY = (pageH - (contentH + inner * 2)) / 2;

    layout_.dialog = Rect{dialogX, dialogY, dialogW, contentH + inner * 2};
    layout_.titleY = dialogY + inner;
    layout_.subTitleY = layout_.titleY + titleLH + metrics.optionPopupTitleGap;
    const int slotY = layout_.subTitleY + titleLH + vGap;
    layout_.hintY = slotY + slotSize + vGap;
    const int keyY = layout_.hintY + hintLH + vGap;

    layout_.slots.clear();
    layout_.slots.reserve(digitCount_);
    const int slotX0 = dialogX + (dialogW - slotRowW) / 2;  // 密码位整行水平居中
    for (int i = 0; i < digitCount_; ++i) {
      layout_.slots.push_back(Rect{slotX0 + i * (slotSize + slotGap), slotY, slotSize, slotSize});
    }

    // 数字键两行: 行优先填充 —— row 0 = 上排(键 0~4 → 1,2,3,4,5),
    // row 1 = 下排(键 5~9 → 6,7,8,9,0); 键块整体水平居中。
    layout_.keys.clear();
    layout_.keys.reserve(kKeyCount);
    const int keysX0 = dialogX + (dialogW - keysBlockW) / 2;
    for (int i = 0; i < kKeyCount; ++i) {
      const int row = i / kKeyCols;  // 0=上排 1=下排
      const int col = i % kKeyCols;  // 行内自左而右
      layout_.keys.push_back(Rect{keysX0 + col * (keySize + keyColGap),
                                  keyY + row * (keySize + keyRowGap), keySize, keySize});
    }

    layoutValid_ = true;
    return layout_;
  }

  // 【作用】确认当前选中数字: 写入下一位; 若已输满全部位, 关闭弹框并把数字码串回传给 onComplete。
  // 【入参】requestUpdate —— 状态变化后请求重绘。
  // 【返回值】无。
  void commitDigit(const std::function<void()>& requestUpdate) {
    digits_.push_back(digitLabel(selectedIndex_));  // 存实际数字值(0~9)
    if (static_cast<int>(digits_.size()) < digitCount_) {
      requestUpdate();
      return;
    }
    std::string code;
    code.reserve(digits_.size());
    for (int d : digits_) code += static_cast<char>('0' + d);
    active_ = false;
    layoutValid_ = false;
    if (onComplete_) onComplete_(code);
    requestUpdate();
  }

  static bool contains(const Rect& rect, const int x, const int y) {
    return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
  }

  bool active_ = false;
  std::string title_;                        // 弹框标题(show 时从 StrId 取)
  int digitCount_ = kDefaultDigitCount;      // 密码位数(方框数)
  std::vector<int> digits_;                  // 已确认的数字值(0~9, 按位序)
  int selectedIndex_ = 0;                    // 当前选中键序号(0~9, 默认 0 = 数字 1)
  std::function<void(const std::string&)> onComplete_;    // 全部输入完成回调
  std::function<void()> onCancelled_;        // 无输入时 Back 取消回调
  mutable Layout layout_;                    // 布局缓存(render 与触摸命中共用)
  mutable bool layoutValid_ = false;         // 缓存是否有效(show 时置 false)
};
