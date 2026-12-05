#pragma once

#include <CrossPointSettings.h>
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <HalTiltSensor.h>
#include <HalShakeSensor.h>  // 晃动翻页(e39p1 MXC6655XA 左右加速度)
#include <Logging.h>
#include <components/bars/tap-zones.h>

#include "MappedInputManager.h"
#include "activities/ActivityManager.h"

namespace ReaderUtils {

constexpr unsigned long GO_HOME_MS = 1000;
constexpr unsigned long GO_BACK_OR_HOME_MS = GO_HOME_MS;
constexpr unsigned long SKIP_HOLD_MS = 700;
constexpr unsigned long BOOKMARK_HOLD_MS = 400;
constexpr unsigned long BOOKMARK_MESSAGE_DURATION_MS = 2500;

enum ReaderTouchAction : freeink::ui::ActionId {
  READER_TOUCH_PREV = 1,
  READER_TOUCH_NEXT = 3,
};

inline void applyOrientation(GfxRenderer& renderer, const uint8_t orientation) {
  switch (orientation) {
    case CrossPointSettings::ORIENTATION::PORTRAIT:
      renderer.setOrientation(GfxRenderer::Orientation::Portrait);
      break;
    case CrossPointSettings::ORIENTATION::LANDSCAPE_CW:
      renderer.setOrientation(GfxRenderer::Orientation::LandscapeClockwise);
      break;
    case CrossPointSettings::ORIENTATION::INVERTED:
      renderer.setOrientation(GfxRenderer::Orientation::PortraitInverted);
      break;
    case CrossPointSettings::ORIENTATION::LANDSCAPE_CCW:
      renderer.setOrientation(GfxRenderer::Orientation::LandscapeCounterClockwise);
      break;
    default:
      break;
  }
}

struct PageTurnResult {
  bool prev;
  bool next;
  bool fromTilt;
};

inline PageTurnResult detectPageTurn(const MappedInputManager& input) {
  const bool usePress = SETTINGS.longPressButtonBehavior == SETTINGS.OFF;
  const bool tiltNext = SETTINGS.tiltPageTurn && halTiltSensor.wasTiltedForward();
  const bool tiltPrev = SETTINGS.tiltPageTurn && halTiltSensor.wasTiltedBack();
  // 晃动翻页(e39p1): 左右加速度变化 → 下一页/上一页。与倾斜翻页独立, 默认开。
  const bool shakeNext = SETTINGS.shakePageTurn && halShakeSensor.wasShakenNext();
  const bool shakePrev = SETTINGS.shakePageTurn && halShakeSensor.wasShakenPrev();
  // [2026-09-29] 反转时前面板键互换改在 MappedInputManager::mapButton 层统一处理(返回↔右键/确认↔左键),
  //   此处不再单独翻转 prev/next 方向, 避免双重翻转。prev=逻辑 Left(互换后=物理 Confirm 键),
  //   next=逻辑 Right(互换后=物理 Back 键)。
  const auto prevButton = MappedInputManager::Button::Left;
  const auto nextButton = MappedInputManager::Button::Right;
  // [2026-08-05] 阅读页补全: 让 Up 与 Left 同逻辑(以 Left 为准 = 上一页/prev)、Down 与 Right 同逻辑(以 Right 为准 = 下一页/next)。
  // 起因: 首页那次全局把 mapButton 的 Up/Down ↔ Left/Right 硬件值对调后, 物理"上/下"键现在报成逻辑 Up/Down,
  // 而阅读页 detectPageTurn 只用 PageBack/PageForward + Left/Right 翻页、不认 Up/Down, 导致上/下键在阅读页失响应。
  // 下面把 Up 并入 prev、Down 并入 next, 与 Left/Right 完全等价(同样遵循 usePress 的 press/release 一致性)。
  const bool upTrig =
      usePress ? input.wasPressed(MappedInputManager::Button::Up) : input.wasReleased(MappedInputManager::Button::Up);
  const bool downTrig = usePress ? input.wasPressed(MappedInputManager::Button::Down)
                                 : input.wasReleased(MappedInputManager::Button::Down);
  const bool prev =
      tiltPrev || shakePrev || upTrig ||
      (usePress ? (input.wasPressed(MappedInputManager::Button::PageBack) || input.wasPressed(prevButton))
                : (input.wasReleased(MappedInputManager::Button::PageBack) || input.wasReleased(prevButton)));
  const bool powerTurn = SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::PAGE_TURN &&
                         input.wasReleased(MappedInputManager::Button::Power);
  const bool next =
      tiltNext || shakeNext || downTrig || powerTurn ||
      (usePress ? (input.wasPressed(MappedInputManager::Button::PageForward) || input.wasPressed(nextButton))
                : (input.wasReleased(MappedInputManager::Button::PageForward) || input.wasReleased(nextButton)));
  return {prev, next, tiltPrev || tiltNext || shakePrev || shakeNext};
}

// [2026-08-19] 长按自动连翻: 按住方向键超过 AUTO_REPEAT_DELAY_MS 后,
//   每 AUTO_REPEAT_INTERVAL_MS 自动翻一页, 直到松开。用于快速扫读 / 一路翻到头。
//   仅当 longPressButtonBehavior==OFF 时启用 —— 否则会与"长按跳章/转屏"冲突(二者都吃"按住"语义)。
//   映射与 detectPageTurn 完全一致: Up/Left=上一页(prev), Down/Right=下一页(next)。
constexpr unsigned long AUTO_REPEAT_DELAY_MS = 600;      // 按下后多久开始连翻
constexpr unsigned long AUTO_REPEAT_INTERVAL_MS = 1000;  // 连翻间隔(ms)

struct AutoRepeatState {
  bool held = false;                // 当前是否处于"按住"状态
  unsigned long repeatStartMs = 0;  // 本次按住起点(用于判断过延迟)
  unsigned long lastRepeatMs = 0;   // 上次连翻时刻(用于间隔节流)
};

// 作用: 检测"按住方向键"是否应在本帧触发一次自动连翻。
//   入参 input=映射后的输入管理器(读 isPressed 判断按住态); st=跨帧保存的连翻状态(调用方作为成员变量持有)。
//   返回值: PageTurnResult{prev,next,fromTilt}, 仅当到达连翻间隔时置 prev/next, 否则皆 false。
//   注意: 首翻由 detectPageTurn 的边沿(wasPressed)在本功能记录"按住起点"的同一帧已触发, 故本函数起点帧返回 false, 不重复翻。
inline PageTurnResult detectAutoRepeatPageTurn(const MappedInputManager& input, AutoRepeatState& st) {
  PageTurnResult r{false, false, false};
  // 长按行为非 OFF(跳章/转屏)时不启用连翻, 直接复位状态返回, 避免与既有长按语义冲突
  if (SETTINGS.longPressButtonBehavior != SETTINGS.OFF) {
    st.held = false;
    return r;
  }
  const bool prevHeld = input.isPressed(MappedInputManager::Button::Up) ||
                        input.isPressed(MappedInputManager::Button::Left);
  const bool nextHeld = input.isPressed(MappedInputManager::Button::Down) ||
                        input.isPressed(MappedInputManager::Button::Right);
  if (!prevHeld && !nextHeld) {
    st.held = false;  // 松手 → 复位, 下次按下从首翻重新开始
    return r;
  }
  const unsigned long now = millis();
  if (!st.held) {
    // 刚开始按住: 记录起点, 本帧不发(首翻已由 detectPageTurn 完成)
    st.held = true;
    st.repeatStartMs = now;
    st.lastRepeatMs = now;
    return r;
  }
  // 已按住: 过延迟后才开始, 之后每隔 INTERVAL 翻一页
  if (now - st.repeatStartMs < AUTO_REPEAT_DELAY_MS) return r;
  if (now - st.lastRepeatMs < AUTO_REPEAT_INTERVAL_MS) return r;
  st.lastRepeatMs = now;
  if (prevHeld) r.prev = true;
  else r.next = true;
  return r;
}

struct TouchPageTurn {
  bool prev;
  bool next;
  unsigned long heldMs;
};

inline TouchPageTurn detectTouchPageTurn(GfxRenderer& renderer, const MappedInputManager& input) {
  TouchPageTurn result{false, false, 0};
  if (!SETTINGS.touchReaderControls || !input.hasTouch()) {
    return result;
  }

  int x = 0;
  int y = 0;
  if (!input.wasScreenTapped(x, y)) {
    return result;
  }

  const int16_t width = static_cast<int16_t>(renderer.getScreenWidth());
  const int16_t height = static_cast<int16_t>(renderer.getScreenHeight());
  const int16_t previousZoneWidth = width / 3;
  const freeink::ui::TapZone zones[] = {
      {freeink::ui::Rect{0, 0, previousZoneWidth, height}, READER_TOUCH_PREV},
      {freeink::ui::Rect{previousZoneWidth, 0, static_cast<int16_t>(width - previousZoneWidth), height},
       READER_TOUCH_NEXT},
  };

  for (const auto& zone : zones) {
    if (!zone.enabled || !zone.rect.contains(static_cast<int16_t>(x), static_cast<int16_t>(y))) continue;
    result.prev = zone.action == READER_TOUCH_PREV;
    result.next = zone.action == READER_TOUCH_NEXT;
    break;
  }
  result.heldMs = gpio.lastTouchHeldMs();
  return result;
}

// Reader menu opens on a downward swipe from the top edge (replaces the old center tap-and-hold).
inline bool isTouchMenuGesture(const MappedInputManager& input) {
  return SETTINGS.touchReaderControls && input.hasTouch() && input.wasMenuGesture();
}

// [2026-11-13 e39p1_touch] 阅读正文横滑翻页手势:
// 【作用】TXT/EPUB 阅读器正文里, 横向滑动即翻页 —— 从左往右滑(SwipeDir::Right)=上一页,
//   从右往左滑(SwipeDir::Left)=下一页。调用方须在本帧把结果 OR 进 prevTriggered/nextTriggered,
//   并且用返回值拦截 handleBackNavigation(否则左缘起手的右滑会被 wasBackGesture 抢先当退出)。
// 【入参】input = MappedInputManager(wasSwipe 读 InputManager 一次性锁存的滑动事件)。
// 【返回值】TouchPageTurn{prev,next,heldMs=0}: 仅横向滑动置位; 纵向滑动(菜单/回主页手势)
//   与点按(tap-slop 28px < 滑动阈值 60px, 二者互斥)不置位, 原语义不受影响。
// 【门控】仅 SETTINGS.touchReaderControls(默认 ON); 函数体整体已在 #ifdef ENABLE_E39P1_TOUCH 内。
// [2026-11-13 根因修复] 原门控还带 `!input.hasTouch()` —— 它转发 gpio.hasTouch() →
//   InputManager::touchDataEnabled, 该成员全仓库从未被置 true(恒 false), 使横滑翻页
//   从未生效: 左缘右滑被 wasBackGesture() 合成 Back 抢成"退出阅读器", 反向滑也不翻页。
//   本函数只在编译了 ENABLE_E39P1_TOUCH 的 env 里存在(该宏仅 e39p1_touch 定义, 等价于
//   "板型带 Hynitron 触摸控制器"), hasTouch 判据既冗余又错误, 直接去掉。
inline TouchPageTurn detectSwipePageTurn(const MappedInputManager& input) {
#ifdef ENABLE_E39P1_TOUCH
  TouchPageTurn result{false, false, 0};
  if (!SETTINGS.touchReaderControls) {
    return result;
  }
  const auto dir = input.wasSwipe();
  if (dir == MappedInputManager::SwipeDir::Right) {
    result.prev = true;  // 从左往右滑 = 上一页
  } else if (dir == MappedInputManager::SwipeDir::Left) {
    result.next = true;  // 从右往左滑 = 下一页
  }
  return result;
#else
  (void)input;
  return {false, false, 0};  // 非触摸 env 恒不翻页: 调用点 !prev && !next 被常量折叠为改动前语义
#endif
}

// One helper, blocking or deferred: the async form starts the refresh and
// returns so the caller can overlap CPU work with the panel's refresh time.
// Async callers must not touch the framebuffer until
// renderer.waitRefreshComplete() and must rebuild the differential baseline
// before the next page turn (the tiled grayscale cleanup does).
// [e39p1 浅字修复 2026-08-06] 普通翻页走 FAST_REFRESH(DU：快、不闪、prev 差分无余影)。
// 计数器 pagesUntilFullRefresh 归零的当次翻页，强制走一次全清重新饱和黑字（治浅字）：
//   调 forceFullClearNext() → 下一次 displayBuffer/displayBufferAsync 清白 _prevFb + 驱动
//   LUT_GC(强驱 BB 组) → 黑字被重新拉实。其余翻页仍 DU，不闪。
// [2026-11-16 用户指令·周期黑刷废除] SETTINGS.getRefreshFrequency() 的自动周期重填已删除：
//   翻页不再周期性黑闪, 残影/浅字重饱和改由 main.cpp onPreRender 的"全局每 20 次操作黑刷"
//   统一承担(2026-11-19 周期 12→20)。本函数仅剩【显式置 1】场景(调用方手动 pagesUntilFullRefresh=1, 如 ghost 清理)
//   会触发一次全清, 消费后解除武装、不再自动累积。
// [2026-11-16 修复·翻页每帧 GC 黑闪] 消费后置 0 是 bug: 触发条件是 "<=1", 归零后的 0 仍满足
//   "<=1" → 消费一次后【每次翻页都 forceFullClearNext】→ 阅读页每帧 GC(full-clear) 黑闪 ~884ms
//   (实机 log: 章节列表页 DU-BB14 正常, 阅读页每帧 GC —— 列表页不走本函数, 恰好反证)。
//   修复: 消费后改置 kRefreshCycleDisarmed(远大于 1), 计数器解除武装, 仅显式置 1 可再触发。
constexpr int kRefreshCycleDisarmed = (1 << 30);  // 武装解除哨兵: 2^30 页内不会再满足 "<=1"
// [2026-10-26] whiteFullRefresh 开关保留: true 时显式触发走 forceSoftClearNext()(LUT_SOFT 白闪)。
inline void displayWithRefreshCycle(const GfxRenderer& renderer, int& pagesUntilFullRefresh,
                                    bool async = false, bool whiteFullRefresh = false) {
  if (pagesUntilFullRefresh <= 1) {
    if (whiteFullRefresh) {
      renderer.forceSoftClearNext();                          // 本次刷新走白刷(LUT_SOFT)：不黑闪，同样重新饱和黑字
    } else {
      renderer.forceFullClearNext();                          // 本次刷新走 GC 全清，重新饱和黑字
    }
    pagesUntilFullRefresh = kRefreshCycleDisarmed;  // [2026-11-16 修复] 消费一次即解除武装(原置 0 仍满足 <=1 → 每页 GC)
  } else {
    pagesUntilFullRefresh--;
  }
  const auto mode = HalDisplay::FAST_REFRESH;  // 普通翻页 = 差分 DU，不黑闪、无余影
  if (async) {
    renderer.displayBufferAsync(mode);
  } else {
    renderer.displayBuffer(mode);
  }
}

// Grayscale anti-aliasing pass. Renders content twice (LSB + MSB) to build
// the grayscale buffer. Only the content callback is re-rendered — status bars
// and other overlays should be drawn before calling this.
// Kept as a template to avoid std::function overhead; instantiated once per reader type.
template <typename RenderFn>
void renderAntiAliased(GfxRenderer& renderer, RenderFn&& renderFn) {
  // [方案B 2026-08-01] 纯 B/W 面板(supportsGrayscale()=false, 如 SSD1680/E39P1)没有灰度路径：
  // 其 copyGrayscale*/displayGrayBuffer 全是空操作。进入本函数会把已显示的 B/W 帧 clearScreen(0x00)
  // 清黑后再"恢复"，导致画面发暗/异常。无灰度能力时直接跳过 AA —— displayWithRefreshCycle 之前已
  // 送出的纯黑白帧即为最终画面（纯 B/W 屏本就该如此）。此单点同时覆盖 TxtReader 及一切调用方。
  if (!renderer.supportsGrayscale()) return;
  if (!renderer.storeBwBuffer()) {
    LOG_ERR("READER", "Failed to store BW buffer for anti-aliasing");
    return;
  }

  renderer.clearScreen(0x00);
  renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
  renderFn();
  renderer.copyGrayscaleLsbBuffers();

  renderer.clearScreen(0x00);
  renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
  renderFn();
  renderer.copyGrayscaleMsbBuffers();

  renderer.displayGrayBuffer();
  renderer.setRenderMode(GfxRenderer::BW);

  renderer.restoreBwBuffer();
}

struct BackNavCallback {
  void* ctx;
  void (*fn)(void*);
};

// Returns true if the back button was consumed (caller should return).
// [2026-09-23 修正] 不再用"父活动常驻栈 + popActivity"返回(大书加载时父活动白占堆 → OOM 重启),
//   改为"打开时打来源标记 + Back 时按需重建"。
// [2026-09-24 修正] 短按 Back 一律回到"上一级界面", 与静默重启续开(type=7/8/9)行为完全一致 —— 用户要求
//   "退出阅读器回到上一级, 不能什么都跳 SDCard, pdf/epub/txt 都要做成一样":
//   - 短按 Back(< GO_BACK_OR_HOME_MS): 按来源三态路由(记住上一级界面, 与 main.cpp 静默重启 type=7/8/9 同构):
//       从最近阅读打开 → goToRecentBooksPicker() 回最近阅读选择器(type=8 同目标);
//       从文件浏览器打开 → goToFileBrowser(filePath) 回文件浏览器并定位本书目录(type=7 同目标);
//       其它入口(Home 继续阅读挂件 / PhonePush / Web / KOReader 同步)→ goHome() 回主页(type=9 同目标)。
//   - 长按 Back(>= GO_BACK_OR_HOME_MS): 保留通用语义 = 回 Home(作为"直接退出阅读器"的逃生通道, 任意来源都回主页)。
// [2026-10-23 修正] 「最近阅读」的两个界面(选择器黑底 / 列表线框)已合并为 RecentBooksPickerActivity,
//   来源枚举随之收敛为三态, 返回时必定回到与进入时相同的选择器界面(用户 10-23 反馈"返回后样式突变")。
// [2026-11-27 响应性修复] latchedBackRelease —— "阻塞期锁存"的返回键松开沿:
//   阅读器排一整页/建索引时主循环被占 ~1.3s, 期间"按下又松开"的返回键在电平上不留痕 →
//   整段丢失(用户表现为"按很多遍才响应一次")。调用方从锁存里捞到该沿后经本参数传入,
//   与正常 wasReleased(Back) 同款路由。长按判定仍用 getHeldTime()(InputManager 仍记得
//   按下/松开的绝对时刻 → 按住时长可还原)。
inline bool handleBackNavigation(const MappedInputManager& mappedInput, ActivityManager& activityManager,
                                 const char* filePath, BackNavCallback goHome,
                                 bool latchedBackRelease = false) {
  // 长按(>= GO_BACK_OR_HOME_MS): 通用语义 = 回 Home(任意来源都回主页, 作为逃生通道)。
  if (mappedInput.isPressed(MappedInputManager::Button::Back) && mappedInput.getHeldTime() >= GO_BACK_OR_HOME_MS) {
    goHome.fn(goHome.ctx);
    return true;
  }
  // 短按(< GO_BACK_OR_HOME_MS): 按来源回到"上一级界面"(与静默重启 type=7/8/9 续开完全一致):
  //   最近阅读 → goToRecentBooksPicker(); 文件浏览器 → goToFileBrowser(filePath); 其它(Home 等) → goHome()。
  if ((mappedInput.wasReleased(MappedInputManager::Button::Back) || latchedBackRelease) &&
      mappedInput.getHeldTime() < GO_BACK_OR_HOME_MS) {
    switch (activityManager.readerOrigin()) {
      case ReaderOrigin::RecentBooks:
        activityManager.goToRecentBooksPicker();    // 从最近阅读打开 → 回最近阅读选择器(黑底反白, 与进入时一致)
        break;
      case ReaderOrigin::FileBrowser:
        activityManager.goToFileBrowser(filePath);  // 从文件浏览器打开 → 回文件浏览器并定位本书目录
        break;
      case ReaderOrigin::None:                     // 其它入口(Home/PhonePush/Web/KOReader)→ 回主页
        goHome.fn(goHome.ctx);
        break;
    }
    return true;
  }
  return false;
}

}  // namespace ReaderUtils
