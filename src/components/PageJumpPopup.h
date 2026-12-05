#pragma once

#include <Arduino.h>  // millis() —— 长返回按键计时
#include <I18n.h>     // I18N / StrId —— 弹框标题与操作提示文案

#include <algorithm>  // std::min/std::max —— 键尺寸上下限
#include <cstdlib>    // std::atoi —— 把输入串转成页码
#include <functional> // std::function —— 完成/取消回调
#include <string>     // std::string —— 当前输入页码串
#include <vector>     // std::vector —— 按键矩形缓存

#include "GfxRenderer.h"         // GfxRenderer(drawRoundedRect / fillRoundedRect / drawText /
                                 //   drawLine / getTextWidth / getLineHeight / getScreenWidth /
                                 //   getScreenHeight); Rect / Color / EpdFontFamily
#include "MappedInputManager.h"  // MappedInputManager(Button / wasPressed / wasReleased /
                                 //   isPressed / wasScreenTouchDown / wasScreenTapped / getRenderer)
#include "components/UITheme.h"  // UITheme::getMetrics() —— 弹框内边距/圆角/分隔线等主题参数
#include "fontIds.h"             // UI_12_FONT_ID / UI_12_FONT_ID —— 提示行与标题/键位字体

// 【作用】PDF 阅读器“跳转页”数字输入弹框（参考截图：标题 + 当前页码显示 + 0-9 ✓ 单行键位 +
//   左下操作提示 + 右下范围）。
//   - 左右键在 0-9 与确认键(OK) 之间循环移动；
//   - 短按确认：光标在数字键时把该数字追加到输入串；光标在 OK 时提交；
//   - 短按返回：已有输入时退格，无输入时取消弹框；
//   - 长按返回（>= kLongBackMs）：直接取消弹框；
//   - 触摸按下选中键位，点击即确认该键（数字追加 / 提交）。
//   绘制由宿主 Activity 编排（本类只提供 render() 画到当前帧缓冲，不主动推屏），
//   因此“画菜单背景 → 画弹框 → displayBuffer”由调用方一次完成。
class PageJumpPopup {
 public:
  static constexpr int kKeyCount = 11;                   // 0,1,2,3,4,5,6,7,8,9,确认(OK)
  static constexpr unsigned long kLongBackMs = 800;      // 长按返回判定阈值(ms)
  static constexpr int kHintLineExtraGap = 10;           // 提示行额外行距(px): 中文提示单倍行距太挤, 每行 +10

  // 【作用】显示弹框并重置输入状态。
  // 【入参】titleId      —— 弹框标题的多语言文案 id（如 STR_GO_TO_PAGE / STR_AUTO_PAGE_TURN_SECONDS）；
  //         minPage      —— 可输入的最小页码/秒数（通常 1 或 2，1-indexed）；
  //         maxPage      —— 可输入的最大页码/秒数（总页数或上限，如 60）；
  //         currentPage  —— 当前所在页码/秒数，作为输入串默认值（越界则留空）；
  //         onComplete   —— 提交后的回调，参数为 clamp 到 [minPage,maxPage] 的值（zeroAsOff 时可为 0）；
  //         onCancelled  —— 取消（无输入短返回或长按返回）的回调（可为空）；
  //         zeroAsOff    —— true 时表示"0 = 关闭"语义（如自动翻页间隔）：空串或显式 "0" 提交 0，
  //                         其余值仍 clamp 到 [minPage,maxPage]（>max 钳上限）。默认 false（普通页码输入）。
  // 【返回值】无。
  void show(StrId titleId, int minPage, int maxPage, int currentPage,
            std::function<void(int)> onComplete, std::function<void()> onCancelled = nullptr,
            bool zeroAsOff = false) {
    title_ = I18N.get(titleId);
    minPage_ = minPage;
    maxPage_ = maxPage;
    maxDigits_ = computeMaxDigits(maxPage_);
    // zeroAsOff 且当前值为 0（关）时留空；否则在 [minPage,maxPage] 内预填当前值，越界也留空。
    currentInput_ = (currentPage >= minPage_ && currentPage <= maxPage_) ? std::to_string(currentPage) : "";
    selectedIndex_ = 0;  // 默认选中 0（与截图一致）
    onComplete_ = std::move(onComplete);
    onCancelled_ = std::move(onCancelled);
    zeroAsOff_ = zeroAsOff;
    backPressStartMs_ = 0;
    backLongTriggered_ = false;
    layoutValid_ = false;
    active_ = true;
  }

  bool isActive() const { return active_; }

  // 【作用】返回弹框"外描边白边"的整体包围矩形（逻辑坐标），供宿主 Activity 在选中键移动时
  //   做窗口化局部刷新(GfxRenderer::displayWindow)——只刷弹框这一小块、不整屏白闪，
  //   消除"按一次左右键弹框就闪一下/消失再出现"的观感。矩形 = 黑色框体(lay.dialog)向外扩
  //   ft(外描边厚度)的白边范围，覆盖 render() 绘制的全部内容(标题/输入/键位/提示/范围)。
  // 【入参】renderer —— 用于取弹框布局(与 render 共用 getLayout 缓存, 选中移动期间布局不变)。
  // 【返回值】Rect —— 弹框外围白边矩形(逻辑坐标), 可直接传给 GfxRenderer::displayWindow。
  Rect dialogWindowRect(const GfxRenderer& renderer) const {
    const Layout& lay = getLayout(renderer);
    const auto& metrics = UITheme::getInstance().getMetrics();
    const int ft = metrics.popupFrameThickness;  // 弹框外描边厚度(render() 中白边外扩量), 见 render() 三重描边
    return Rect{lay.dialog.x - ft, lay.dialog.y - ft, lay.dialog.width + ft * 2, lay.dialog.height + ft * 2};
  }

  // 【作用】消费本帧按键/触摸输入（模态：激活时吞掉所有按键）。
  //   左右键 —— 在 11 个键位间循环移动；
  //   短确认 —— 数字键追加一位，确认键提交并回调 onComplete；
  //   短返回 —— 有输入则退格，无输入则取消并回调 onCancelled；
  //   长返回 —— 按住 >= kLongBackMs 直接取消；
  //   触摸按下 —— 仅切换选中；触摸点击 —— 选中并立即确认。
  // 【入参】input         —— 按键/触摸管理器；
  //       requestUpdate —— 状态变化后请求重绘的回调。
  // 【返回值】true = 弹框已激活并消费了本次输入；false = 弹框未激活。
  bool handleInput(MappedInputManager& input, const std::function<void()>& requestUpdate) {
    if (!active_) return false;

    int tx = 0;
    int ty = 0;
    if (input.wasScreenTouchDown(tx, ty)) {
      // 作用: 手指按下仅切换选中，不立即确认（与 NumberPadPopup/OptionPopup 交互一致）。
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
      // 作用: 检测“按下后抬起”的点击。命中键位则选中并立即确认该键。
      const Layout& lay = getLayout(input.getRenderer());
      for (int i = 0; i < kKeyCount; ++i) {
        if (contains(lay.keys[i], tx, ty)) {
          selectedIndex_ = i;
          activateSelected(requestUpdate);
          return true;
        }
      }
      return true;  // 点弹框内其它区域/弹框外均不关闭（避免误触丢失输入）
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

    if (input.wasPressed(MappedInputManager::Button::Back)) {
      // 作用: 记录返回键按下时刻，用于后续长按判定。
      backPressStartMs_ = millis();
      backLongTriggered_ = false;
      return true;
    }
    if (input.isPressed(MappedInputManager::Button::Back) && !backLongTriggered_ &&
        (millis() - backPressStartMs_ >= kLongBackMs)) {
      // 作用: 返回键按住达到阈值 → 触发取消（长返回）。
      backLongTriggered_ = true;
      cancel(requestUpdate);
      return true;
    }
    if (input.wasReleased(MappedInputManager::Button::Back)) {
      if (backLongTriggered_) {
        // 长返回已在本帧之前的某轮处理过取消，释放时不再动作。
        return true;
      }
      if (!currentInput_.empty()) {
        currentInput_.pop_back();  // 退格
        requestUpdate();
      } else {
        cancel(requestUpdate);  // 无输入时短返回 = 取消
      }
      return true;
    }

    if (input.wasPressed(MappedInputManager::Button::Confirm)) {
      activateSelected(requestUpdate);
      return true;
    }

    return true;  // 模态：其余按键一并吞掉
  }

  // 【作用】把弹框整体画到当前帧缓冲（不推屏，由宿主 Activity 统一 displayBuffer）。
  //   弹框描边与标题/分隔线样式与 NumberPadPopup 保持一致（三重圆角描边）。
  // 【入参】renderer —— 画布（只读绘制接口）。
  // 【返回值】无。
  void render(const GfxRenderer& renderer) const {
    if (!active_) return;
    const Layout& lay = getLayout(renderer);
    const auto& metrics = UITheme::getInstance().getMetrics();

    const int ft = metrics.popupFrameThickness;          // 弹框外描边厚度
    const int radius = metrics.popupCornerRadius;        // 外框圆角
    const int inner = metrics.optionPopupInnerPadding;   // 内容区与框边内边距
    const int keyRadius = metrics.optionPopupSelectionRadius;  // 键位圆角
    const int slotLine = 1;                              // 未选中键描边线宽

    // 弹框底（与 OptionPopup/NumberPadPopup 同款三重 fillRoundedRect 描边）：
    // 白色外圈 → 黑色框体 → 白色内芯，叠出 2px 圆角描边效果。
    renderer.fillRoundedRect(lay.dialog.x - ft, lay.dialog.y - ft, lay.dialog.width + ft * 2,
                             lay.dialog.height + ft * 2, radius + ft, Color::White);
    renderer.fillRoundedRect(lay.dialog.x, lay.dialog.y, lay.dialog.width, lay.dialog.height, radius, Color::Black);
    renderer.fillRoundedRect(lay.dialog.x + ft, lay.dialog.y + ft, lay.dialog.width - ft * 2,
                             lay.dialog.height - ft * 2, radius - ft > 0 ? radius - ft : 0, Color::White);

    // 标题
    renderer.drawCenteredText(UI_12_FONT_ID, lay.titleY, title_.c_str(), true, EpdFontFamily::BOLD);

    // 当前输入页码显示（截图中输入串下方有一条水平线）
    const char* display = currentInput_.empty() ? "" : currentInput_.c_str();
    const int displayW = renderer.getTextWidth(UI_12_FONT_ID, display, EpdFontFamily::REGULAR);
    const int displayX = lay.inputX + (lay.inputW - displayW) / 2;
    const int inputLineY = lay.inputY + lay.inputH - 2;
    renderer.drawText(UI_12_FONT_ID, displayX, lay.inputY, display, true, EpdFontFamily::REGULAR);
    renderer.drawLine(lay.inputX, inputLineY, lay.inputX + lay.inputW, inputLineY, true);

    // 键位：0-9 + OK 单行排列；选中键黑底白字，未选中键白底黑描边。
    for (int i = 0; i < kKeyCount; ++i) {
      const Rect& key = lay.keys[i];
      const bool selected = (i == selectedIndex_);
      if (selected) {
        renderer.fillRoundedRect(key.x, key.y, key.width, key.height, keyRadius, Color::Black);
      } else {
        // [2026-10-14 修复覆盖重绘鬼影] 取消选中的键必须先把整块填白清掉上一帧残留的黑底,
        //   否则只描边会在旧黑底上留黑块(窗口化/覆盖重绘时表现为鬼影/噪点)。
        renderer.fillRoundedRect(key.x, key.y, key.width, key.height, keyRadius, Color::White);
        renderer.drawRoundedRect(key.x, key.y, key.width, key.height, slotLine, keyRadius, true);
      }
      const char* label = (i == kKeyCount - 1) ? "OK"  // 末位确认键: 原为 U+2713 "✓" 勾选符, 现改为 "OK" 文字
                                               : kDigitLabels[i];
      const int textW = renderer.getTextWidth(UI_12_FONT_ID, label, EpdFontFamily::REGULAR);
      const int lineH = renderer.getLineHeight(UI_12_FONT_ID);
      renderer.drawText(UI_12_FONT_ID, key.x + (key.width - textW) / 2,
                        key.y + (key.height - lineH) / 2, label, !selected, EpdFontFamily::REGULAR);
    }

    // 左下操作提示（4 行，小字）。行距取布局统一算出的 lay.hintsLineH（= 行高 + 10），
    // 避免中文提示行在单倍行距下相互挤贴。
    const int hintStep = lay.hintsLineH;
    renderer.drawText(UI_12_FONT_ID, lay.hintsX, lay.hintsY, I18N.get(StrId::STR_PAGE_JUMP_MOVE), true,
                      EpdFontFamily::REGULAR);
    renderer.drawText(UI_12_FONT_ID, lay.hintsX, lay.hintsY + hintStep, I18N.get(StrId::STR_PAGE_JUMP_SHORT_BACK), true,
                      EpdFontFamily::REGULAR);
    renderer.drawText(UI_12_FONT_ID, lay.hintsX, lay.hintsY + hintStep * 2,
                      I18N.get(StrId::STR_PAGE_JUMP_LONG_BACK), true, EpdFontFamily::REGULAR);
    renderer.drawText(UI_12_FONT_ID, lay.hintsX, lay.hintsY + hintStep * 3,
                      I18N.get(StrId::STR_PAGE_JUMP_SHORT_CONFIRM), true, EpdFontFamily::REGULAR);

    // 右下范围：标题 + 最小页 + 最大页
    const char* rangeLabel = I18N.get(StrId::STR_PAGE_JUMP_RANGE);
    const std::string minStr = std::to_string(minPage_);
    const std::string maxStr = std::to_string(maxPage_);
    const int rangeLabelW = renderer.getTextWidth(UI_12_FONT_ID, rangeLabel, EpdFontFamily::REGULAR);
    const int minW = renderer.getTextWidth(UI_12_FONT_ID, minStr.c_str(), EpdFontFamily::REGULAR);
    const int maxW = renderer.getTextWidth(UI_12_FONT_ID, maxStr.c_str(), EpdFontFamily::REGULAR);
    // 与左侧提示同用 hintStep 行距，使“范围/最小/最大”三行与左侧 4 行逐行对齐。
    renderer.drawText(UI_12_FONT_ID, lay.rangeX - rangeLabelW, lay.hintsY, rangeLabel, true,
                      EpdFontFamily::REGULAR);
    renderer.drawText(UI_12_FONT_ID, lay.rangeX - minW, lay.hintsY + hintStep, minStr.c_str(), true,
                      EpdFontFamily::REGULAR);
    renderer.drawText(UI_12_FONT_ID, lay.rangeX - maxW, lay.hintsY + hintStep * 2, maxStr.c_str(), true,
                      EpdFontFamily::REGULAR);
  }

 private:
  // 弹框内部几何（每帧缓存，show() 时失效；布局与触摸命中共用）
  struct Layout {
    Rect dialog{0, 0, 0, 0};  // 弹框整体矩形
    int titleY = 0;           // 标题行顶边 y
    int inputX = 0;           // 输入区左边界
    int inputY = 0;           // 输入区顶边 y
    int inputW = 0;           // 输入区宽度
    int inputH = 0;           // 输入区高度
    int hintsX = 0;           // 左下提示左边界
    int hintsY = 0;           // 左下提示顶边 y
    int hintsLineH = 0;       // 提示/范围行的行距（行高 + 额外间隙，缓解中文行拥挤）
    int rangeX = 0;           // 右下范围右边界（文本右对齐用）
    std::vector<Rect> keys;   // 11 个键位矩形
  };

  // 0-9 的文本标签（确认键单独用 "OK"）。
  static constexpr const char* kDigitLabels[kKeyCount - 1] = {"0", "1", "2", "3", "4", "5", "6", "7", "8", "9"};

  // 【作用】计算最大页码的十进制位数，限制输入串长度（避免用户输入无意义的超长页码）。
  // 【入参】maxPage —— 最大页码。
  // 【返回值】maxPage 的位数（>=1）。
  static int computeMaxDigits(int maxPage) {
    if (maxPage <= 0) return 1;
    int digits = 1;
    while (maxPage >= 10) {
      ++digits;
      maxPage /= 10;
    }
    return digits;
  }

  // 【作用】计算/取回弹框布局缓存。文本测量开销大且触摸按下是水平触发，
  //   故 show() 后首次用到时算一次并缓存。
  //   键位为单行 11 个（0-9 + ✓），在弹框内容区内水平居中。
  // 【入参】renderer —— 用于测量字体行高与屏幕尺寸。
  // 【返回值】布局缓存（只读引用）。
  const Layout& getLayout(const GfxRenderer& renderer) const {
    if (layoutValid_) return layout_;

    const auto& metrics = UITheme::getInstance().getMetrics();
    const int pageW = renderer.getScreenWidth();
    const int pageH = renderer.getScreenHeight();
    const int inner = metrics.optionPopupInnerPadding;
    const int margin = metrics.optionPopupDialogSideMargin;

    const int titleLH = renderer.getLineHeight(UI_12_FONT_ID);
    const int hintLH = renderer.getLineHeight(UI_12_FONT_ID);
    // 提示/范围行的实际行距：在单倍行高基础上每行再加 kHintLineExtraGap，
    // 解决中文提示行（回退字体字形高于请求字体）相互挤贴的问题。
    const int hintsLineH = hintLH + kHintLineExtraGap;
    const int keyGap = 6;           // 相邻键位间隙
    const int vGap = 10;            // 各区块之间垂直间距
    const int inputH = titleLH + 6; // 输入显示区高度（含下划线余量）

    // 键位尺寸：在屏幕可用宽度内尽量排满，但不超过上限、不低于下限。
    int keySize = (pageW - margin * 2 - inner * 2 - (kKeyCount - 1) * keyGap) / kKeyCount;
    keySize = std::min(keySize, 44);  // 上限：过大屏幕不让键无限变大
    keySize = std::max(keySize, 24);  // 下限：极窄屏保证可点

    const int keysBlockW = kKeyCount * keySize + (kKeyCount - 1) * keyGap;

    // 提示块高度 = 前 3 行的行距 + 末行自身行高 = hintsLineH*3 + hintLH。
    // 较原先的 hintLH*4 多出 3×kHintLineExtraGap(=30px)，故线框高度同步增高以容纳。
    const int hintsBlockH = hintsLineH * 3 + hintLH;
    // 弹框内容区高度 = 标题 + 分隔 + 输入区 + 键位 + 提示
    const int contentH = titleLH + metrics.optionPopupTitleGap + inputH + vGap + keySize + vGap + hintsBlockH;
    const int dialogW = keysBlockW + inner * 2;
    const int dialogH = contentH + inner * 2;
    const int dialogX = (pageW - dialogW) / 2;
    const int dialogY = (pageH - dialogH) / 2;

    layout_.dialog = Rect{dialogX, dialogY, dialogW, dialogH};
    layout_.titleY = dialogY + inner;
    layout_.inputY = layout_.titleY + titleLH + metrics.optionPopupTitleGap;
    layout_.inputX = dialogX + inner;
    layout_.inputW = dialogW - inner * 2;
    layout_.inputH = inputH;

    const int keyY = layout_.inputY + inputH + vGap;
    const int keysX0 = dialogX + inner;
    layout_.keys.clear();
    layout_.keys.reserve(kKeyCount);
    for (int i = 0; i < kKeyCount; ++i) {
      layout_.keys.push_back(Rect{keysX0 + i * (keySize + keyGap), keyY, keySize, keySize});
    }

    layout_.hintsY = keyY + keySize + vGap;
    layout_.hintsX = dialogX + inner;
    layout_.hintsLineH = hintsLineH;  // 供 render() 与 range 块共用同一行距
    layout_.rangeX = dialogX + dialogW - inner;

    layoutValid_ = true;
    return layout_;
  }

  // 【作用】确认当前选中键：数字键追加一位；确认键提交并回调 onComplete。
  //   提交时把输入串转成整数并 clamp 到 [minPage_, maxPage_]；空串视为 minPage_。
  // 【入参】requestUpdate —— 状态变化后请求重绘的回调。
  // 【返回值】无。
  void activateSelected(const std::function<void()>& requestUpdate) {
    if (selectedIndex_ == kKeyCount - 1) {
      // 确认键：提交
      // zeroAsOff 语义（自动翻页间隔等 "0 = 关" 场景）：
      //   空串或显式 "0" 都表示关闭，直接提交 0；其余值再 clamp 到 [minPage_, maxPage_]。
      if (zeroAsOff_ && (currentInput_.empty() || currentInput_ == "0")) {
        active_ = false;
        layoutValid_ = false;
        if (onComplete_) onComplete_(0);
        requestUpdate();
        return;
      }
      int page = minPage_;
      if (!currentInput_.empty()) {
        page = std::atoi(currentInput_.c_str());
      }
      if (page < minPage_) page = minPage_;
      if (page > maxPage_) page = maxPage_;
      active_ = false;
      layoutValid_ = false;
      if (onComplete_) onComplete_(page);
      requestUpdate();
      return;
    }

    // 数字键：最多允许 maxDigits_ 位
    if (static_cast<int>(currentInput_.length()) < maxDigits_) {
      currentInput_ += static_cast<char>('0' + selectedIndex_);
      requestUpdate();
    }
  }

  // 【作用】取消弹框：关闭并触发 onCancelled（如有）。
  // 【入参】requestUpdate —— 状态变化后请求重绘的回调。
  // 【返回值】无。
  void cancel(const std::function<void()>& requestUpdate) {
    active_ = false;
    layoutValid_ = false;
    if (onCancelled_) onCancelled_();
    requestUpdate();
  }

  static bool contains(const Rect& rect, int x, int y) {
    return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
  }

  bool active_ = false;
  std::string title_;                       // 弹框标题（show 时从 StrId 取）
  std::string currentInput_;                // 当前已输入的页码串
  int minPage_ = 1;                         // 最小页码
  int maxPage_ = 1;                         // 最大页码
  int maxDigits_ = 1;                       // 最大可输入位数
  int selectedIndex_ = 0;                   // 当前选中键序号（0-9 → OK）
  bool zeroAsOff_ = false;                  // true 时 0/空 = 关闭语义（提交 0，而非 minPage）
  unsigned long backPressStartMs_ = 0;      // 返回键按下时刻（用于长按判定）
  bool backLongTriggered_ = false;          // 长返回是否已触发（防止释放时再次动作）
  std::function<void(int)> onComplete_;    // 提交回调
  std::function<void()> onCancelled_;       // 取消回调
  mutable Layout layout_;                  // 布局缓存（render 与触摸命中共用）
  mutable bool layoutValid_ = false;        // 缓存是否有效（show 时置 false）
};
