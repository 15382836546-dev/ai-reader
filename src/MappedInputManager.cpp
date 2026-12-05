// ---------------------------------------------------------------------------
// 本文件引入的头文件及其提供的【宏 / 类型 / 函数】:
//   "MappedInputManager.h" → class MappedInputManager; enum class Button / SwipeDir;
//                            struct Labels / RowTouch; HalGPIO; INT32_MAX(经 HalGPIO.h
//                            传递引入的 <cstdint> 宏); 本类全部成员函数声明。
//   <BoardConfig.h>        → 【仅 ENABLE_E39P1_TOUCH】BoardConfig::hasTouch();
//                            inline BoardProfile ACTIVE; enum class TouchController
//                            (None / Hynitron)。
//   <GfxRenderer.h>        → GfxRenderer::tapToLogical() / getScreenWidth() /
//                            getScreenHeight() / getOrientation(); 方向枚举
//                            PortraitInverted / LandscapeCounterClockwise。
//   <algorithm>            → std::max(); std::abs() 的 int 重载。
//   <cstdlib>              → C 库 abs 系列(手势位移差计算)。
//   "CrossPointSettings.h" → 全局 SETTINGS; CrossPointSettings::PREV_NEXT /
//                            NEXT_PREV / SIDE_BUTTONS_DISABLED; 成员
//                            frontButtonBack/Confirm/Left/Right、sideButtonLayout、
//                            showButtonLabels。
//   "components/UITheme.h" → UITheme::getInstance() / getTheme() / getMetrics();
//                            struct Rect(经 BaseTheme.h); BaseTheme::
//                            getButtonHintRect()(仅 ENABLE_E39P1_TOUCH)。
// ---------------------------------------------------------------------------
#include "MappedInputManager.h"

#ifdef ENABLE_E39P1_TOUCH
#include <BoardConfig.h>  // BoardConfig::hasTouch(): 读运行期 ACTIVE.touch.controller(原 gpio.hasTouch() 恒 false)
#endif
#include <GfxRenderer.h>

#include <algorithm>
#include <cstdlib>

#include "CrossPointSettings.h"
#include "components/UITheme.h"

// 【作用】活动内部"额外刷新一次按键"的统一入口(转发 HalGPIO::update())。
// 【入参】无。【返回值】无。
// 【根因 · 2026-11-14 e39p1_touch 三个传书页返回提示词失效】
//   main.cpp::loop() 的顺序是: gpio.update() → e39p1TouchPoll()(每帧唯一一次喂触摸)
//   → activityManager.loop()。InputManager::update() 开头把 touchPressedEvent /
//   touchReleasedEvent 清零, 而 e39p1_touch 的触摸边沿【只由 feedTouch() 注入】, 不在
//   serviceTouch() 里重新采样。PhoneTransferActivity / CrossPointWebServerActivity 的
//   handleClient() 紧循环每 64 次迭代就调一次 mappedInput.update(), 一帧最多 7 次 ——
//   本帧的 tap 边沿在 Activity 查 wasPressed(Back) 之前已被抹掉, wasHintBarTap() 里的
//   wasScreenTapped() 恒 false, 于是"返回/Exit"提示词点了没反应(三个传书入口同因)。
//   非触摸 env 走 #ifdef 外的裸 gpio.update(), 与改动前字节级等价。
void MappedInputManager::update() const {
#ifdef ENABLE_E39P1_TOUCH
  // 作用: wasTouchPressedEdge()/wasTouchReleasedEdge() —— 读本帧桥接层注入的
  //       一次性触摸边沿(true=有边沿), 在清边沿之前保存。
  const bool touchPressEdge = gpio.wasTouchPressedEdge();
  const bool touchReleaseEdge = gpio.wasTouchReleasedEdge();
#endif
  // 作用: gpio.update() —— ① advanceSyntheticKey() 推进 CMD:KEY 合成键状态机;
  //       ② InputManager::update() 采样真实按键并清零全部 one-shot 边沿;
  //       ③ 刷新 USB 连接状态。这三项保持原样, 物理键响应不受本次改动影响。
  gpio.update();
#ifdef ENABLE_E39P1_TOUCH
  // 作用: restoreTouchEdges(...) —— 把刚被清零的触摸边沿原样写回。
  //       不清按键边沿: 按键已由本次 update() 重新采样, 写回反而会造成重复触发。
  gpio.restoreTouchEdges(touchPressEdge, touchReleaseEdge);
#endif
}

// 【作用】阻塞期补采样按键(见 MappedInputManager.h 同名注释)。
// 【入参】无。【返回值】无。
// 【线程】只允许主循环任务调用。
void MappedInputManager::sampleDuringBlocking() const {
  // 采样 + 把本次产生的真实按键沿锁存进 gpio(触摸边沿的保存/写回在 HalGPIO 内做)。
  gpio.sampleInputOnly();
}

// 【作用】读锁存里的"按下沿"(逻辑键)。锁存由阻塞期补采样写入, 跨帧存活到
//   clearLatchedEdges()。
// 【入参】button —— 逻辑键。【返回值】true = 阻塞期内出现过该键的按下沿。
bool MappedInputManager::latchedWasPressed(const Button button) const {
  return mapButton(button, &HalGPIO::latchedWasPressed);
}

// 【作用】读锁存里的"松开沿"(逻辑键)。见 latchedWasPressed 注释。
bool MappedInputManager::latchedWasReleased(const Button button) const {
  return mapButton(button, &HalGPIO::latchedWasReleased);
}

// 【作用】锁存里是否有任何按键沿(不分逻辑键)。
bool MappedInputManager::latchedWasAnyPressed() const {
  return gpio.latchedPressedMask() != 0 || gpio.latchedReleasedMask() != 0;
}

// 【作用】锁存里是否有任何松开沿。
bool MappedInputManager::latchedWasAnyReleased() const {
  return gpio.latchedReleasedMask() != 0;
}

bool MappedInputManager::isFrontButtonRemapped() const {
  // [2026-09-29] 阅读方向=反转(竖屏180)时前面板键按 返回↔右键 / 确认↔左键 互换(功能+提示同步)。
  //   仅看 renderer 实时方向(读者与其菜单渲染为反转态时成立), 主页/设置等竖屏 UI 不受影响。
  //   去掉旧的 frontButtonFollowOrientation 开关: 反转即自动互换, 不再需要单独开关。
  const auto orientation = renderer.getOrientation();
  return orientation == GfxRenderer::PortraitInverted || orientation == GfxRenderer::LandscapeCounterClockwise;
}

bool MappedInputManager::mapButton(const Button button, bool (HalGPIO::*fn)(uint8_t) const) const {
  const auto sideLayout = SETTINGS.sideButtonLayout;
  // [2026-09-29] 反转(竖屏180)时前面板键按 返回↔右键 / 确认↔左键 互换(功能+提示同步)。
  const bool swap = isFrontButtonRemapped();

  switch (button) {
    case Button::Back:
      // [2026-09-29] 反转时返回键与右键互换: 逻辑 Back 改读物理右键(frontButtonRight)。
      return (gpio.*fn)(swap ? SETTINGS.frontButtonRight : SETTINGS.frontButtonBack);
    case Button::Confirm:
      // [2026-09-29] 反转时确认键与左键互换: 逻辑 Confirm 改读物理左键(frontButtonLeft)。
      return (gpio.*fn)(swap ? SETTINGS.frontButtonLeft : SETTINGS.frontButtonConfirm)
#ifdef LONGCLICK
             || (gpio.*fn)(HalGPIO::BTN_POWER)
#endif
          ;
    case Button::Left:
      // [2026-08-19] 按键重排(撤销 2026-08-05 的硬件值对调): Left 恢复映射到前面板左键
      //   SETTINGS.frontButtonLeft(逻辑 Left = 前面板左键, 自然映射)。
      //   Up/Down 改回侧边键 HalGPIO::BTN_UP/BTN_DOWN; 翻页语义不变(检测仍把 Up/Down/Left/Right 全并入 prev/next)。
      // [2026-09-29] 反转时左键与确认键互换: 逻辑 Left 改读物理确认键(frontButtonConfirm)。
      return (gpio.*fn)(swap ? SETTINGS.frontButtonConfirm : SETTINGS.frontButtonLeft);
    case Button::Right:
      // [2026-08-19] 同 Left, Right 恢复映射到前面板右键 SETTINGS.frontButtonRight(自然映射)。
      // [2026-09-29] 反转时右键与返回键互换: 逻辑 Right 改读物理返回键(frontButtonBack)。
      return (gpio.*fn)(swap ? SETTINGS.frontButtonBack : SETTINGS.frontButtonRight);
    case Button::Up:
      // [2026-08-20] Swap Side Buttons 全局生效: 物理侧边"上"键语义由 sideButtonLayout 决定,
      //   与阅读页 PageBack/PageForward 共用同一设置(PREV_NEXT=上键=上一页/上一项,
      //   NEXT_PREV=上键=下一页/下一项, DISABLED=侧边键整体失效)。
      //   首页/设置/列表/浏览器等所有 activity 都走逻辑 Up/Down 做上下导航, 故在此统一拦截即可全局生效,
      //   不必逐个 activity 改。阅读页 detectPageTurn 同样把 Up=prev/Down=next, 与本分支一致(不会双翻),
      //   并顺带修掉旧代码 NEXT_PREV 时 Button::Up/Down 与 PageBack/PageForward 方向相反的 bug。
      // [2026-09-08 需求] Up/Down 关联的物理键值整体对调(逻辑 Up 读物理下键、逻辑 Down 读物理上键):
      //   下面是【交换后】的对应关系, 与 2026-08-20 版本相反 —— PREV_NEXT 下 Up->BTN_DOWN / Down->BTN_UP,
      //   NEXT_PREV 下 Up->BTN_UP / Down->BTN_DOWN(即两个 case 的 switch 分支整体互换)。
      //   影响面: 所有用逻辑 Up/Down 的界面(列表/设置/弹框/OptionPopup)以及 NavNext/NavPrevious 一起翻转;
      //   PageBack/PageForward 是独立 case, 不受本次改动影响(阅读页侧键翻页方向保持原样)。
      switch (sideLayout) {
        // [2026-10-13] 反转(竖屏180)时上/下键整体互换(swap = isFrontButtonRemapped):
        //   逻辑 Up 读【原 Down 的物理键】、逻辑 Down 读【原 Up 的物理键】, 与前面板键同为"整块控制翻转 180°"。
        case CrossPointSettings::PREV_NEXT:
          return (gpio.*fn)(swap ? HalGPIO::BTN_UP : HalGPIO::BTN_DOWN);
        case CrossPointSettings::NEXT_PREV:
          return (gpio.*fn)(swap ? HalGPIO::BTN_DOWN : HalGPIO::BTN_UP);
        case CrossPointSettings::SIDE_BUTTONS_DISABLED:
        default:
          return false;
      }
    case Button::Down:
      // [2026-08-20] 同 Up: 物理侧边"下"键语义随 sideButtonLayout 翻转(DISABLED 时同样失效)。
      // [2026-09-08] 与 Up 同步对调(见上), PREV_NEXT 下 Down->BTN_UP / NEXT_PREV 下 Down->BTN_DOWN。
      switch (sideLayout) {
        // [2026-10-13] 与 Button::Up 同步对调(见上方): 反转时逻辑 Down ↔ 原 Up 的物理键。
        case CrossPointSettings::PREV_NEXT:
          return (gpio.*fn)(swap ? HalGPIO::BTN_DOWN : HalGPIO::BTN_UP);
        case CrossPointSettings::NEXT_PREV:
          return (gpio.*fn)(swap ? HalGPIO::BTN_UP : HalGPIO::BTN_DOWN);
        case CrossPointSettings::SIDE_BUTTONS_DISABLED:
        default:
          return false;
      }
    case Button::Power:
      // Power button bypasses remapping.
      return (gpio.*fn)(HalGPIO::BTN_POWER);
    case Button::PageBack:
      // Reader page navigation uses side buttons and can be swapped via settings.
      // [2026-09-09 修复] 阅读页"上一页"必须与逻辑 Up 读【同一个物理键】, 否则会同键双触发。
      //   【故障现象】2026-09-08 把 Up/Down 的物理键值整体对调后, PREV_NEXT 下变成:
      //     Button::Up          -> BTN_DOWN   → ReaderUtils.h:63 upTrig       -> prev
      //     Button::PageForward -> BTN_DOWN   → ReaderUtils.h:74 PageForward  -> next
      //   即【同一个物理下键】同时点亮 prev 与 next; 而 PdfReaderActivity.cpp:212 是
      //   `if (prevTriggered) ... else if (nextTriggered)`, prev 优先 → 任何侧键都只做"上一页"
      //   → currentPage 永远被钳在 0 → 日志表现为"按 Up 和 Down 都渲染 page 0"。
      //   物理上键同理(Down->BTN_UP 与 PageBack->BTN_UP 撞在一起)。
      //   【修法】PageBack/PageForward 直接委托给 Up/Down: 物理上不可能再失步,
      //   以后再调 Up/Down 的映射, 阅读页翻页方向自动跟随, 无需同步改两处。
      return mapButton(Button::Up, fn);
    case Button::PageForward:
      // [2026-09-09] 同上: "下一页"与逻辑 Down 严格同键。
      return mapButton(Button::Down, fn);
    case Button::NavNext:
      // [2026-09-29] 移除原 frontButtonFollowOrientation 翻转: 反转时仅 4 个前面板键互换(已在上方 Back/Confirm/Left/Right
      //   处理), 侧边 Up/Down 保持原样(阅读方向需求仅要求前面板键互换)。
      //   NavNext = 侧下 + 前右; 互换后"前右"实为物理 Back 键(执行 Right 功能)。
      return mapButton(Button::Down, fn) || mapButton(Button::Right, fn);
    case Button::NavPrevious:
      // NavPrevious = 侧上 + 前左; 互换后"前左"实为物理 Confirm 键(执行 Left 功能)。
      return mapButton(Button::Up, fn) || mapButton(Button::Left, fn);
  }

  return false;
}

namespace {
constexpr float LEFT_EDGE_BACK_GESTURE_FRAC_X = 0.25f;
constexpr float BOTTOM_EDGE_BACK_GESTURE_FRAC_Y = 0.14f;
constexpr float TOP_EDGE_MENU_GESTURE_FRAC_Y = 0.14f;
constexpr unsigned long TOUCH_DOWN_SELECT_DELAY_MS = 90;
constexpr unsigned long TOUCH_HELD_OVERRIDE_WINDOW_MS = 250;
}  // namespace

bool MappedInputManager::hasTouch() const { return gpio.hasTouch(); }

void MappedInputManager::rememberTouchHeldTime() const {
  touchHeldOverrideValid = true;
  touchHeldOverrideMs = gpio.lastTouchHeldMs();
  touchHeldOverrideAt = millis();
}

bool MappedInputManager::wasScreenTapped(int& x, int& y) const {
  float nx = 0.0f;
  float ny = 0.0f;
  if (!gpio.wasTouchTap(nx, ny)) return false;
  renderer.tapToLogical(nx, ny, x, y);
  rememberTouchHeldTime();
  return true;
}

// 【作用】把本帧一次干净屏幕点击折算成 Button::Confirm 短按(详见头文件声明)。
//   [2026-11-14 用户指令] 阅读器正文不画提示条, 点正文即"确认"弹 menu; 图片预览
//   点图片即"确认"弹"是否设置为关机壁纸/睡眠封面"的确认框。
// 【入参】excludeHintBar —— true 时排除底部提示带(含 20px 最近点容差)。
// 【返回值】true = 本帧有一次可用点击; 非 e39p1_touch env 恒 false。
bool MappedInputManager::wasTapAsConfirm(const bool excludeHintBar) const {
#ifdef ENABLE_E39P1_TOUCH
  int tx = 0;
  int ty = 0;
  // 作用: wasScreenTapped(tx, ty) —— 取本帧 tap 并换成与绘制同坐标系的逻辑坐标。
  //       InputManager::wasTouchTap() 已否决拖动(>28px)/滑动(>=60px)/超长按(>2s),
  //       故横滑翻页、下拉菜单手势都不会被误折算成确认键。
  if (!wasScreenTapped(tx, ty)) {
    return false;
  }
  if (excludeHintBar) {
    // 作用: UITheme::getInstance().getMetrics() —— 取当前主题底部提示带高度(Lyra/Base=40px)。
    //   +20 是 wasHintBarTap() 的 kHintTapSlackPx(矩形外最近点容差): 点到提示带上方
    //   20px 内仍会被提示词命中, 必须一并排除, 否则一次点击会既合成按键又开确认框。
    constexpr int kHintTapSlackPx = 20;
    const int hintBand = UITheme::getInstance().getMetrics().buttonHintsHeight + kHintTapSlackPx;
    if (ty >= renderer.getScreenHeight() - hintBand) {
      return false;
    }
  }
  return true;
#else
  (void)excludeHintBar;
  return false;  // 非触摸版保持原样: 屏幕不产生确认键
#endif
}

bool MappedInputManager::wasScreenTouchDown(int& x, int& y) const {
  float nx = 0.0f;
  float ny = 0.0f;
  unsigned long heldMs = 0;
  if (!gpio.isTouchTapCandidate(nx, ny, heldMs)) return false;
  if (heldMs < TOUCH_DOWN_SELECT_DELAY_MS) return false;
  renderer.tapToLogical(nx, ny, x, y);
  return true;
}

bool MappedInputManager::isScreenTouchHeld(int& x, int& y) const {
  // Live contact position while the finger is down (no tap-slop gate) — drag tracking.
  float nx = 0.0f;
  float ny = 0.0f;
  if (!gpio.isTouchHeldAt(nx, ny)) return false;
  renderer.tapToLogical(nx, ny, x, y);
  return true;
}

bool MappedInputManager::wasTapInRect(const int x, const int y, const int width, const int height) const {
  int tx = 0;
  int ty = 0;
  return wasScreenTapped(tx, ty) && tx >= x && tx < x + width && ty >= y && ty < y + height;
}

bool MappedInputManager::listItemFromPoint(const int x, const int y, int& index, const int itemCount,
                                           const int selectedIndex, const int listTop, const int listHeight,
                                           const bool hasSubtitle, const int pageStartOverride,
                                           const int rowStepOverride) const {
  // [2026-11-14 e39p1_touch] 提示条点击让路: 落在提示词命中区的点不属于任何列表行。
  //   否则自绘列表(rowTouch)/标准列表(listItemFromPoint)会在 Activity 查询
  //   wasReleased(Confirm)/ButtonNavigator 之前抢先 return, 使提示词点击无响应。
  //   门控与 wasHintBarTap 一致, 非触摸 env 恒 false(见本文件末尾的 #else 定义)。
  if (isHintBarTapPoint(x, y)) return false;
  if (itemCount <= 0) return false;
  if (y < listTop || y >= listTop + listHeight) return false;

  const auto& theme = UITheme::getInstance().getTheme();
  // 作用: getListRowStep() —— 取主题默认行距(Lyra 40px); 自定义行高列表(SD 浏览器 60px)
  //   用 rowStepOverride 覆盖, 否则"画在 60px 行、按 40px 命中"会选中错误的条目。
  const int rowStep = (rowStepOverride > 0) ? rowStepOverride : theme.getListRowStep(hasSubtitle);
  if (rowStep <= 0) return false;

  // 作用: getListPageItems() —— 主题默认每页行数(contentHeight / 默认行距);
  //   自定义行距时按同一行距重算, 保证 pageStart 与绘制层 (i - pageStartIndex)*rowH 同口径。
  int pageItems = (rowStepOverride > 0) ? std::max(1, listHeight / rowStepOverride)
                                        : theme.getListPageItems(listHeight, hasSubtitle);
  if (pageItems <= 0) return false;
  // [2026-11-14 e39p1_touch] 视口: 绘制层已经按 Activity::listPageStart() 翻页,
  //   命中换算必须用同一页首项, 否则点当前视口第 N 行会被算到"选中项所在页"去。
  //   pageStartOverride < 0 时保持旧推导, 不影响未接入视口的界面。
  const int pageStart = (pageStartOverride >= 0)
                            ? pageStartOverride
                            : std::max(0, selectedIndex / pageItems) * pageItems;
  const int row = (y - listTop) / rowStep;
  const int tapped = pageStart + row;
  if (row < 0 || row >= pageItems || tapped >= itemCount) return false;
  index = tapped;
  return true;
}

bool MappedInputManager::wasListItemTapped(int& index, const int itemCount, const int selectedIndex, const int listTop,
                                           const int listHeight, const bool hasSubtitle,
                                           const int pageStartOverride, const int rowStepOverride) const {
  int tx = 0;
  int ty = 0;
  return wasScreenTapped(tx, ty) &&
         listItemFromPoint(tx, ty, index, itemCount, selectedIndex, listTop, listHeight, hasSubtitle,
                           pageStartOverride, rowStepOverride);
}

bool MappedInputManager::wasListItemTouchedDown(int& index, const int itemCount, const int selectedIndex,
                                                const int listTop, const int listHeight, const bool hasSubtitle,
                                                const int pageStartOverride, const int rowStepOverride) const {
  int tx = 0;
  int ty = 0;
  return wasScreenTouchDown(tx, ty) &&
         listItemFromPoint(tx, ty, index, itemCount, selectedIndex, listTop, listHeight, hasSubtitle,
                           pageStartOverride, rowStepOverride);
}

MappedInputManager::RowTouch MappedInputManager::rowTouch(int& row, const int top, const int rowStep,
                                                          const int rowCount, const int xStart, const int xEnd,
                                                          const int rowHeight) const {
  if (rowStep <= 0 || rowCount <= 0) return RowTouch::None;
  const auto hit = [&](const int x, const int y) {
    // [2026-11-14 e39p1_touch] 同 listItemFromPoint: 提示条命中区的点击归 wasHintBarTap,
    //   自绘菜单/书签等用 rowTouch 的界面不能在按下沿就把高亮抢走并 return。
    if (isHintBarTapPoint(x, y)) return false;
    if (x < xStart || x >= xEnd || y < top) return false;
    const int r = (y - top) / rowStep;
    if (r >= rowCount) return false;
    if (rowHeight > 0 && (y - top) % rowStep >= rowHeight) return false;
    row = r;
    return true;
  };
  int x = 0;
  int y = 0;
  if (wasScreenTouchDown(x, y) && hit(x, y)) return RowTouch::Down;
  if (wasScreenTapped(x, y) && hit(x, y)) return RowTouch::Tap;
  return RowTouch::None;
}

MappedInputManager::RowTouch MappedInputManager::colTouch(int& col, const int left, const int colStep,
                                                          const int colCount, const int yStart, const int yEnd,
                                                          const int colWidth) const {
  if (colStep <= 0 || colCount <= 0) return RowTouch::None;
  const auto hit = [&](const int x, const int y) {
    // [2026-11-14 e39p1_touch] 同上: 确认弹窗的左右按钮命中也让开底部提示条点击。
    if (isHintBarTapPoint(x, y)) return false;
    if (y < yStart || y >= yEnd || x < left) return false;
    const int c = (x - left) / colStep;
    if (c >= colCount) return false;
    if (colWidth > 0 && (x - left) % colStep >= colWidth) return false;
    col = c;
    return true;
  };
  int x = 0;
  int y = 0;
  if (wasScreenTouchDown(x, y) && hit(x, y)) return RowTouch::Down;
  if (wasScreenTapped(x, y) && hit(x, y)) return RowTouch::Tap;
  return RowTouch::None;
}

bool MappedInputManager::decodeSwipe(int& sx, int& sy, int& ex, int& ey) const {
  float nxs = 0.0f;
  float nys = 0.0f;
  float nxe = 0.0f;
  float nye = 0.0f;
  if (!gpio.wasSwipe(nxs, nys, nxe, nye)) return false;
  renderer.tapToLogical(nxs, nys, sx, sy);
  renderer.tapToLogical(nxe, nye, ex, ey);
  return true;
}

MappedInputManager::SwipeDir MappedInputManager::wasSwipe() const {
  int sx = 0;
  int sy = 0;
  int ex = 0;
  int ey = 0;
  if (!decodeSwipe(sx, sy, ex, ey)) return SwipeDir::None;
  const int dx = ex - sx;
  const int dy = ey - sy;
  if (std::abs(dx) >= std::abs(dy)) {
    return dx < 0 ? SwipeDir::Left : SwipeDir::Right;
  }
  return dy < 0 ? SwipeDir::Up : SwipeDir::Down;
}

bool MappedInputManager::wasBackGesture() const {
  // Back = left-to-right swipe starting near the left edge. Edge-anchored so that
  // mid-screen horizontal swipes stay available to activities that consume
  // SwipeDir::Left/Right (e.g. percent selection, image viewer).
  int sx = 0;
  int sy = 0;
  int ex = 0;
  int ey = 0;
  if (!decodeSwipe(sx, sy, ex, ey)) return false;
  const bool hit = sx <= renderer.getScreenWidth() * LEFT_EDGE_BACK_GESTURE_FRAC_X && ex > sx &&
                   std::abs(ex - sx) > std::abs(ey - sy);
  if (hit) rememberTouchHeldTime();
  return hit;
}

bool MappedInputManager::wasMenuGesture() const {
  // Downward swipe starting at the top edge (mirror of the bottom-edge home gesture).
  int sx = 0;
  int sy = 0;
  int ex = 0;
  int ey = 0;
  if (!decodeSwipe(sx, sy, ex, ey)) return false;
  const int topEdgeBottom = static_cast<int>(renderer.getScreenHeight() * TOP_EDGE_MENU_GESTURE_FRAC_Y);
  const bool hit = sy <= topEdgeBottom && ey > sy && std::abs(ey - sy) > std::abs(ex - sx);
  if (hit) rememberTouchHeldTime();
  return hit;
}

bool MappedInputManager::wasHomeGesture() const {
  int sx = 0;
  int sy = 0;
  int ex = 0;
  int ey = 0;
  if (decodeSwipe(sx, sy, ex, ey)) {
    const int bottomEdgeTop =
        renderer.getScreenHeight() - static_cast<int>(renderer.getScreenHeight() * BOTTOM_EDGE_BACK_GESTURE_FRAC_Y);
    if (sy >= bottomEdgeTop && ey < sy && std::abs(ey - sy) > std::abs(ex - sx)) {
      rememberTouchHeldTime();
      return true;
    }
  }
  return false;
}

#ifdef ENABLE_E39P1_TOUCH  // 提示条点击合成按键整套仅 e39p1_touch 编译: 其它 env 不新增成员/虚函数/每帧判定
// 【作用】纯几何: 求点 (x,y) 命中的底部提示条 slot(硬件位序 0..3), 带最近点容差。
//   不含任何门控, 供 wasHintBarTap()(合成按键)与 isHintBarTapPoint()(列表让路)共用,
//   保证两者用的是【同一套命中区】—— 否则会出现"一边算命中提示条、一边仍算列表行"。
// 【入参】x/y —— tapToLogical() 后的逻辑屏幕坐标; bestSlot —— 输出命中的硬件位序(0..3)。
// 【返回值】true = 命中(距离 ≤ kHintTapSlackPx); false = 主题未声明矩形或点离得太远。
bool MappedInputManager::hintBarSlotAt(const int x, const int y, int& bestSlot) const {
  const auto& theme = UITheme::getInstance().getTheme();
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  constexpr int kHintTapSlackPx = 20;  // 矩形外最近点仍算命中的容差(px)
  int bestDist = INT32_MAX;
  bestSlot = -1;
  for (int slot = 0; slot < 4; ++slot) {
    const Rect rect = theme.getButtonHintRect(slot, screenW, screenH);
    if (rect.width <= 0 || rect.height <= 0) {
      continue;  // 该主题声明此 slot 无命中区
    }
    // 点到矩形外的有符号外距(在矩形内为 0), x/y 取大者为 Chebyshev 距离
    const int dx = (x < rect.x) ? rect.x - x : (x >= rect.x + rect.width ? x - (rect.x + rect.width - 1) : 0);
    const int dy = (y < rect.y) ? rect.y - y : (y >= rect.y + rect.height ? y - (rect.y + rect.height - 1) : 0);
    const int dist = std::max(dx, dy);
    if (dist < bestDist) {
      bestDist = dist;
      bestSlot = slot;
    }
  }
  return bestSlot >= 0 && bestDist <= kHintTapSlackPx;
}

// 【作用】列表/弹窗命中让路判定(详见 MappedInputManager.h 声明)。
//   门控与 wasHintBarTap 首行完全一致: 提示条点击功能关着、非触摸板、提示条没画时
//   一律返回 false, 列表命中行为与改动前逐字节等价。
// 【入参】x/y —— 逻辑屏幕坐标。
// 【返回值】true = 该点归提示条, 调用方应放弃把它判成列表行/按钮。
bool MappedInputManager::isHintBarTapPoint(const int x, const int y) const {
  if (!hintBarTapsEnabled || !BoardConfig::hasTouch() || !SETTINGS.showButtonLabels) {
    return false;
  }
  int slot = -1;
  return hintBarSlotAt(x, y, slot);
}

// [2026-11-13 e39p1_touch] 底部按键提示条"点击合成按键"检测。
// 【作用】触摸板型(e39p1_touch)上, 用户点底部提示条的提示词(返回/确认/左/右)时,
//   把这次点击合成为对应逻辑按键的按下/松开沿, 让不认识触摸的旧界面零改动获得
//   "可点提示条"。在 wasPressed/wasReleased 入口处统一注入。
// 【入参】button: 调用方正在查询的逻辑按键(Back/Confirm/Left/Right/...)。
// 【返回值】true = 本帧有一次落在 button 对应提示词命中区内的屏幕点击。
// 【命中链路】
//   1. 门控: 总开关 hintBarTapsEnabled(main.cpp 每帧按活动覆写, 阅读器正文关闭)
//      && BoardConfig::hasTouch() && SETTINGS.showButtonLabels(提示条没画就没有可点目标)。
//      [2026-11-13 根因修复] 原判据 gpio.hasTouch() 转发 InputManager::hasTouch(), 后者
//      返回运行期成员 touchDataEnabled —— 该标志全仓库仅三处出现(.h 里默认 false、
//      hasTouch() 读取、serviceTouch() 早退判断), 从未被置 true, 故恒 false。
//      e39p1_touch 走 E39P1Touch.cpp::e39p1TouchPoll() → InputManager::feedTouch() 外部
//      注入触摸, 根本不经过 serviceTouch(), 更不会去置这个标志 → 本函数首行永远 return
//      false, 提示词点击合成按键完全失效(列表点击走 wasScreenTapped 不受影响, 故只有
//      提示条失灵)。
//      注意【不要】反向去修 InputManager::hasTouch(): UITheme::getMetrics() 在 touch=true
//      时把 buttonHintsHeight 置 0, 会让提示条消失、getButtonHintRect 高度归零, 属更大回归。
//      改用 BoardConfig::hasTouch()(签名: inline bool hasTouch(); 语义: 读运行期 ACTIVE,
//      判断 ACTIVE.touch.controller != TouchController::None): e39p1_touch = Hynitron → true,
//      出厂无触摸 e39p1 及其它全部板型都是 NO_TOUCH → false。
//      [2026-11-13 二次收口] 上述整套功能另用 #ifdef ENABLE_E39P1_TOUCH 包裹: 其它 env
//      连代码都不编译(无 .bss 成员、无主题虚函数、无每帧额外判定)。
//   2. 取屏幕点击逻辑坐标(wasScreenTapped → renderer.tapToLogical, 与绘制同坐标系)。
//   3. 对 slot0..3 逐个调 UITheme 当前主题的 getButtonHintRect(slot, screenW, screenH)
//      —— 坐标与 drawButtonHints 绘制几何严格一致(见各主题实现)。
//   4. 命中判定: 点在矩形内直接命中; 不在任何矩形内时取 Chebyshev 距离最近者,
//      距离 ≤ kHintTapSlackPx(20px) 也算命中 —— 兜住 X3 布局 10px 间隙/边缘半指误差。
//   5. slot→逻辑按键: slot 即硬件位序(HalGPIO::BTN_BACK=0..BTN_RIGHT=3), 按用户
//      按键重排(SETTINGS.frontButtonBack 等)反解出该硬件位当前承载的逻辑功能 ——
//      与 mapLabels 的 labelForHardware 同一张映射表: 提示词写的是"这个硬件位现在
//      执行哪个逻辑功能", 点它就该触发那个逻辑功能(竖屏180 时标签不互换, 2026-10-14
//      已定, 故此处也不做方向互换)。
//   6. [2026-11-13 修复] 组合逻辑键展开: ButtonNavigator::getNextButtons()/
//      getPreviousButtons() 返回 NavNext / NavPrevious(ButtonNavigator.h:49-50),
//      经 mapButton 展开为 NavNext = Down|Right、NavPrevious = Up|Left。提示条只有
//      前面板 4 个槽位(侧键 Up/Down 无槽位), 故这两个组合键在提示条上等价于
//      Right / Left。旧代码直接 `logical == button`, logical 只可能是四个基础键,
//      与组合键永不相等 → SD 卡文件浏览器等所有 ButtonNavigator 列表界面点
//      Left/Right 提示词都不触发上下移动(物理键因 mapButton 展开仍正常)。
//      注意: 竖屏180 的 swap 只在阅读器生效, 而阅读器由 main.cpp 关掉本开关, 故
//      这里沿用"标签逻辑键"语义、不做方向互换, 与 mapLabels 保持一致。
bool MappedInputManager::wasHintBarTap(const Button button) const {
  if (!hintBarTapsEnabled || !BoardConfig::hasTouch() || !SETTINGS.showButtonLabels) {
    return false;
  }

  int tx = 0;
  int ty = 0;
  if (!wasScreenTapped(tx, ty)) {
    return false;
  }

  // 作用: hintBarSlotAt() —— 与 isHintBarTapPoint() 共用的同一套几何命中(含 20px 容差),
  //   保证"合成按键"和"列表让路"对同一次点击给出一致结论。
  int bestSlot = -1;
  if (!hintBarSlotAt(tx, ty, bestSlot)) {
    return false;
  }

  // slot = 硬件位序, 反解用户重排后的逻辑功能(与 mapLabels/labelForHardware 同表)
  const uint8_t hw = static_cast<uint8_t>(bestSlot);
  Button logical;
  if (hw == SETTINGS.frontButtonBack) {
    logical = Button::Back;
  } else if (hw == SETTINGS.frontButtonConfirm) {
    logical = Button::Confirm;
  } else if (hw == SETTINGS.frontButtonLeft) {
    logical = Button::Left;
  } else if (hw == SETTINGS.frontButtonRight) {
    logical = Button::Right;
  } else {
    return false;  // 该硬件位未绑定前面板逻辑键(异常配置), 不合成
  }

  // 组合逻辑键展开(见命中链路 6): 把调用方查询的 NavNext/NavPrevious 折算成
  // 提示条上唯一可能命中的基础逻辑键; 其余组合键(PageBack/PageForward、Up/Down、
  // Power 等)只对应侧键或无槽位, 保持 false。
  Button target = button;
  if (button == Button::NavNext) {
    target = Button::Right;
  } else if (button == Button::NavPrevious) {
    target = Button::Left;
  }
  return logical == target;
}
#else   // !ENABLE_E39P1_TOUCH
// 【作用】非触摸板型上"提示条让路"恒不生效: 没有 touch 数据源、提示条点击合成本就未编译,
//   列表/弹窗命中必须保持改动前的原样。头文件里本函数是无条件声明的, 故此处给定义。
// 【入参】x/y —— 未使用。【返回值】恒 false。
bool MappedInputManager::isHintBarTapPoint(const int x, const int y) const {
  (void)x;
  (void)y;
  return false;
}
#endif  // ENABLE_E39P1_TOUCH

bool MappedInputManager::wasPressed(const Button button) const {
  if (button == Button::Back && wasBackGesture()) return true;
#ifdef ENABLE_E39P1_TOUCH
  // [2026-11-13 e39p1_touch] 提示条点击合成: 命中提示词 = 对应逻辑按键按下
  if (wasHintBarTap(button)) return true;
#endif
  return mapButton(button, &HalGPIO::wasPressed);
}

bool MappedInputManager::wasReleased(const Button button) const {
  if (button == Button::Back && wasBackGesture()) return true;
#ifdef ENABLE_E39P1_TOUCH
  // [2026-11-13 e39p1_touch] 同 wasPressed: 点击同时合成按下+松开沿, 兼容只查 wasReleased 的界面
  if (wasHintBarTap(button)) return true;
#endif
  return mapButton(button, &HalGPIO::wasReleased);
}

bool MappedInputManager::isPressed(const Button button) const { return mapButton(button, &HalGPIO::isPressed); }

bool MappedInputManager::wasAnyPressed() const { return gpio.wasAnyPressed(); }

bool MappedInputManager::wasAnyReleased() const { return gpio.wasAnyReleased(); }

unsigned long MappedInputManager::getHeldTime() const {
  if (!gpio.wasAnyPressed() && !gpio.wasAnyReleased() && touchHeldOverrideValid &&
      millis() - touchHeldOverrideAt <= TOUCH_HELD_OVERRIDE_WINDOW_MS) {
    return touchHeldOverrideMs;
  }
  touchHeldOverrideValid = false;
  return gpio.getHeldTime();
}

MappedInputManager::Labels MappedInputManager::mapLabels(const char* back, const char* confirm, const char* previous,
                                                         const char* next) const {
  // [2026-10-14] 提示条标签恒按"硬件位序"(BACK/CONFIRM/LEFT/RIGHT 屏上从左到右)返回, 不再随竖屏180互换:
  //   drawButtonHints(BaseTheme/LyraTheme/RoundedRaffTheme)把 btn1..btn4 画在提示条固定左→右位置,
  //   竖屏180 时整屏连同提示条一起转 180°, 标签自然落在对应物理键上方 —— 在此再互换一次属双重翻转,
  //   翻转后顺序变成 Right/Left/Select/Resume, 与正常竖屏的 Resume/Select/Left/Right 不一致
  //   (用户 2026-10-14 要求"所有界面都要保持这个一致")。
  //   仅去掉【标签】互换; mapButton 的【按键功能】互换(反转时 返回↔右键/确认↔左键)保持不变。
  //   按键重排(frontButtonBack 等用户自定义映射)仍生效: 标签跟随逻辑功能所在硬件位。
  auto labelForHardware = [&](uint8_t hw) -> const char* {
    if (hw == SETTINGS.frontButtonBack) {
      return back;
    }
    if (hw == SETTINGS.frontButtonConfirm) {
      return confirm;
    }
    if (hw == SETTINGS.frontButtonLeft) {
      return previous;
    }
    if (hw == SETTINGS.frontButtonRight) {
      return next;
    }
    return "";
  };

  return {labelForHardware(HalGPIO::BTN_BACK), labelForHardware(HalGPIO::BTN_CONFIRM),
          labelForHardware(HalGPIO::BTN_LEFT), labelForHardware(HalGPIO::BTN_RIGHT)};
}

int MappedInputManager::getPressedFrontButton() const {
  // Scan the raw front buttons in hardware order.
  // This bypasses remapping so the remap activity can capture physical presses.
  if (gpio.wasPressed(HalGPIO::BTN_BACK)) {
    return HalGPIO::BTN_BACK;
  }
  if (gpio.wasPressed(HalGPIO::BTN_CONFIRM)) {
    return HalGPIO::BTN_CONFIRM;
  }
  if (gpio.wasPressed(HalGPIO::BTN_LEFT)) {
    return HalGPIO::BTN_LEFT;
  }
  if (gpio.wasPressed(HalGPIO::BTN_RIGHT)) {
    return HalGPIO::BTN_RIGHT;
  }
  return -1;
}
