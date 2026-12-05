#pragma once

#include <HalGPIO.h>

class GfxRenderer;

class MappedInputManager {
 public:
  enum class Button { Back, Confirm, Left, Right, Up, Down, Power, PageBack, PageForward, NavNext, NavPrevious };
  enum class SwipeDir { None, Left, Right, Up, Down };

  struct Labels {
    const char* btn1;
    const char* btn2;
    const char* btn3;
    const char* btn4;
  };

  MappedInputManager(HalGPIO& gpio, const GfxRenderer& renderer) : gpio(gpio), renderer(renderer) {}

  // 【作用】刷新真实按键/合成按键边沿(转发 HalGPIO::update())。活动在耗时紧循环里
  //   额外调用它以保持物理键响应; e39p1_touch 下会先保存再写回本帧的一次性触摸
  //   边沿, 避免桥接层注入的 tap 被 InputManager::update() 清掉。
  // 【入参】无。【返回值】无。
  void update() const;
  // [2026-11-13 e39p1_touch] 底部按键提示条"点击合成按键"总开关: 开启时 wasPressed/wasReleased
  //   会先做 wasHintBarTap 命中检测(点提示词 = 对应逻辑按键)。main.cpp 每帧按当前活动设置
  //   (阅读器正文关闭 —— 底部 40px 是阅读区, 提示条也不画在那里)。mutable: update()/查询
  //   接口全是 const, 开关由外层 main 循环写入。
#ifdef ENABLE_E39P1_TOUCH
  void setHintBarTapsEnabled(bool enabled) const { hintBarTapsEnabled = enabled; }
#endif
  // 作用: 清掉一次性输入边沿(按键/触摸的按下/松开沿), 供 ActivityManager 在切换活动后调用,
  //   避免触发切换的那个松开沿泄漏到刚进入的新活动(例: 长按 Confirm 开书后松手, 新阅读器误开菜单)。
  //   只清 one-shot 边沿, 不动 isPressed 电平态, 长按跨切换不受影响。
  void consumeInputEdges() const { gpio.clearInputEdges(); }
  // ── [2026-11-27 阻塞期按键沿锁存] ────────────────────────────────────────────
  // 【背景】活动在主循环里做长阻塞操作(阅读器排一整页 / 建索引, 单页实测 ~1.3s)时,
  //   主循环不再调 gpio.update() → InputManager 只在"两次采样的电平差"上产生沿 →
  //   阻塞窗口内"按下又松开"的短按整段丢失(用户: 按键按很多遍才响应一次)。
  // 【作用】阻塞期内定期调本方法补采样: 采到的按下/松开沿被"锁存"下来, 阻塞结束后
  //   由活动用 latchedWasPressed/latchedWasReleased 取走消费, 一次短按也不会丢。
  // 【线程】只允许主循环任务调用(与 gpio.update() 同一线程; InputManager 非线程安全)。
  // 【注意】调用点必须【已经消费完本帧的按键边沿】再调用 —— 本方法内部会重新采样,
  //   InputManager::update() 开头会清零一次性边沿(触摸边沿已做保存/写回保护)。
  void sampleDuringBlocking() const;
  // 读锁存里的按键沿(逻辑键, 走与 wasPressed 相同的硬件映射/反转规则)。
  bool latchedWasPressed(Button button) const;
  bool latchedWasReleased(Button button) const;
  bool latchedWasAnyPressed() const;
  bool latchedWasAnyReleased() const;
  void clearLatchedEdges() const { gpio.clearLatchedEdges(); }
  bool wasPressed(Button button) const;
  bool wasReleased(Button button) const;
  bool isPressed(Button button) const;
  bool hasTouch() const;
  bool wasScreenTapped(int& x, int& y) const;
  // 【作用】把本帧一次干净的屏幕点击折算成 Button::Confirm 的一次短按, 供调用方 OR 进
  //   wasPressed/wasReleased(Confirm) 分支 —— 阅读器正文点按开菜单、图片预览点按弹确认框。
  //   仅 e39p1_touch 生效; 其它 env 恒 false, 现有按键语义零变化。
  // 【入参】excludeHintBar —— true: 排除底部按键提示带及其 20px 命中容差(该区域已由
  //         wasHintBarTap 合成按键, 画了提示条的图片查看器传 true, 避免一次点击既切图
  //         又开菜单); false: 全屏任意位置都算(阅读器正文不画提示条, 传 false)。
  // 【返回值】true = 本帧有一次可用点击; false = 无点击/点在提示带上/非 e39p1_touch。
  bool wasTapAsConfirm(bool excludeHintBar = false) const;
  bool wasScreenTouchDown(int& x, int& y) const;
  bool isScreenTouchHeld(int& x, int& y) const;
  bool wasTapInRect(int x, int y, int width, int height) const;
  // [2026-11-14 e39p1_touch] pageStartOverride >= 0 时, 用调用方给的"列表视口页首项"
  //   替代默认的 (selectedIndex / pageItems * pageItems) 推导 —— 滑动翻页后选中项
  //   可以停留在别的页, 但触摸命中必须按【当前显示页】换算行号。默认 -1 = 旧行为。
  //   rowStepOverride > 0 时改用调用方真实行距(自定义行高列表), 默认 -1 = 主题默认行距。
  bool wasListItemTapped(int& index, int itemCount, int selectedIndex, int listTop, int listHeight,
                         bool hasSubtitle, int pageStartOverride = -1, int rowStepOverride = -1) const;
  bool wasListItemTouchedDown(int& index, int itemCount, int selectedIndex, int listTop, int listHeight,
                              bool hasSubtitle, int pageStartOverride = -1, int rowStepOverride = -1) const;

  // Combined touch interaction for a band of equal rows with caller-supplied
  // geometry — the shared hit-test for lists the theme helpers above do not
  // cover (custom row heights, option prompts, menus). Down = a held
  // tap-candidate is on a row (update the selection highlight); Tap = a tap
  // released on one (activate). rowHeight limits the hit to the top rowHeight
  // px of each step (0 = the full step, no gap band).
  enum class RowTouch : uint8_t { None, Down, Tap };
  RowTouch rowTouch(int& row, int top, int rowStep, int rowCount, int xStart = 0, int xEnd = INT32_MAX,
                    int rowHeight = 0) const;
  // Horizontal variant for side-by-side button pairs (confirmation prompts).
  RowTouch colTouch(int& col, int left, int colStep, int colCount, int yStart, int yEnd, int colWidth = 0) const;

  SwipeDir wasSwipe() const;
  bool wasHomeGesture() const;
  bool wasMenuGesture() const;
  bool wasAnyPressed() const;
  bool wasAnyReleased() const;
  unsigned long getHeldTime() const;
  const GfxRenderer& getRenderer() const { return renderer; }
  Labels mapLabels(const char* back, const char* confirm, const char* previous, const char* next) const;
  // Returns the raw front button index that was pressed this frame (or -1 if none).
  int getPressedFrontButton() const;

  // True when the front-button layout is remapped because the screen is rendered rotated
  // (currently only INVERTED / 竖屏180): 返回↔右键 / 确认↔左键 互换(功能+提示同步)。
  // Keyed on the live renderer orientation, so portrait UI (home, settings) never swaps while the
  // reader and its menus do. Replaces the old opt-in frontButtonFollowOrientation toggle (反转即自动互换).
  [[nodiscard]] bool isFrontButtonRemapped() const;

 private:
  HalGPIO& gpio;
  // Logical-to-physical button mapping depends on what the user is actually looking at: when the
  // screen is rendered rotated, the directional buttons must flip to match. The renderer is the only
  // authority on the *live* orientation (the reader rotates it and restores portrait on exit), so we
  // read it here instead of CrossPointSettings.orientation, which is just the persisted reader
  // preference and stays "rotated" even while portrait UI like home/settings is on screen.
  const GfxRenderer& renderer;

  bool mapButton(Button button, bool (HalGPIO::*fn)(uint8_t) const) const;
  bool wasBackGesture() const;
  // [2026-11-13 e39p1_touch] 提示条点击检测: 命中主题 getButtonHintRect(slot) 后按用户按键
  //   重排(SETTINGS.frontButton*)反解出逻辑按键, 与入参 button 相等才返回 true。
#ifdef ENABLE_E39P1_TOUCH
  bool wasHintBarTap(Button button) const;
  // 【作用】纯几何提示条 slot 命中(含 20px 容差), 不含门控; 供上面两个入口共用。
  // 【入参】x/y —— 逻辑屏幕坐标; bestSlot —— 输出命中的硬件位序(0..3)。
  // 【返回值】true = 命中; false = 该主题无矩形或点离得太远。
  bool hintBarSlotAt(int x, int y, int& bestSlot) const;
#endif
  // 【作用】判断屏幕点是否落在底部按键提示条的命中区(含 20px 最近点容差)。
  //   rowTouch / colTouch / listItemFromPoint 在把点击判成列表行之前用它让路:
  //   e39p1_touch 下提示条点击由 wasHintBarTap() 在 wasPressed/wasReleased 里合成
  //   逻辑按键, 而自绘菜单/书签的 rowTouch 命中区可能盖到屏底提示带 —— 一旦抢先
  //   命中就 Activate 菜单项并 return, 后面的 wasReleased(Confirm)/ButtonNavigator
  //   根本不执行, Confirm/Left/Right 提示词永远没响应(2026-11-14 修复)。
  //   门控与 wasHintBarTap 完全一致(开关 + 触摸板 + 提示条可见), 非触摸 env 恒 false,
  //   其它板型零行为变化。
  // 【入参】x/y —— tapToLogical() 之后的逻辑屏幕坐标(与绘制、wasHintBarTap 同系)。
  // 【返回值】true = 该点归提示条, 列表/弹窗命中应放弃; false = 常规列表区域。
  bool isHintBarTapPoint(int x, int y) const;
  // Fetch the pending swipe (if any) and map both endpoints to logical screen coords
  bool decodeSwipe(int& sx, int& sy, int& ex, int& ey) const;
  bool listItemFromPoint(int x, int y, int& index, int itemCount, int selectedIndex, int listTop, int listHeight,
                         bool hasSubtitle, int pageStartOverride = -1, int rowStepOverride = -1) const;
  void rememberTouchHeldTime() const;

  mutable bool touchHeldOverrideValid = false;
  mutable unsigned long touchHeldOverrideMs = 0;
  mutable unsigned long touchHeldOverrideAt = 0;
#ifdef ENABLE_E39P1_TOUCH
  mutable bool hintBarTapsEnabled = true;  // [2026-11-13 e39p1_touch] 默认开, main.cpp 每帧按活动覆写
#endif
};
