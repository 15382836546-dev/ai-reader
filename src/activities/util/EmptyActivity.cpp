#include "EmptyActivity.h"

#include <Arduino.h>             // ESP.restart()(经 silentRestart 间接调用); Arduino 核心环境
#include <components/UITheme.h>  // GUI 宏(UITheme.h:50 = UITheme::getInstance().getTheme()) + ThemeMetrics(topPadding/headerHeight 标题栏几何)
#include <fontIds.h>             // UI_12_FONT_ID —— 屏中提示词字号(与 CloudBookDownload/各弹窗提示同款)

#include "SilentRestart.h"  // clearNavigationRecord()(清 RTC navPath 防"回设置"分支抢跑) + silentRestart(bool skipBlackFlash)

// ============================================================================
// EmptyActivity.cpp —— "启动中"跳板页实现(头文件有完整职责说明)
//
// 【框架管线要点 2026-11-10 实测教训】本框架的推屏路径 = render task 每轮调
// currentActivity->render(RenderLock&&), 由 render 实现【自己】在末尾调
// renderer.displayBuffer() 上屏(基类 Activity.h:96 默认空实现不推屏)。
// onEnter 里直接画 framebuffer 只改内存不上屏 —— 首版把绘制全放 onEnter +
// render() 留空, render task 空渲染后无人推屏, requestUpdateAndWait 等到的
// 是"空渲染完成", 屏幕从未显示跳板页就重启了(用户实测"直接静默重启"根因)。
// 修正: 绘制+推屏全部在 render(), onEnter 只负责等待与重启。
// ============================================================================

EmptyActivity::EmptyActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, StrId titleId,
                             StrId messageId)
    : Activity("EmptyStartup", renderer, mappedInput), titleId_(titleId), messageId_(messageId) {}

// [2026-11-11 进书堆闸] 字符串标题构造重载: titleText_ 非空 → render 画动态书名标题;
//   titleId_ 保持默认(REGULAR 无意义键不会被用到, 因 titleText_ 优先)。
//   注: Activity 构造第一参 "EmptyStartup" 是日志/调试用活动名, 与标题显示无关。
EmptyActivity::EmptyActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                             const std::string& title, StrId messageId)
    : Activity("EmptyStartup", renderer, mappedInput),
      titleId_(StrId::STR_STARTING_UP),  // 占位: titleText_ 非空时 render 不取它
      messageId_(messageId),
      titleText_(title) {}

// 【作用】等 render task 完成"绘制 + 推屏"(本页首帧真实上屏)后触发静默重启。
//         调用上下文: ActivityManager::loop() 的 Replace 分支(ActivityManager.cpp:215,
//         已 lock.unlock 后调 onEnter, 此处调 requestUpdateAndWait 无持锁死锁风险)。
// 【入参】无。
// 【返回值】无; silentRestart(true) 内部 ESP.restart() 后本函数不返回。
void EmptyActivity::onEnter() {
  Activity::onEnter();

  // 作用: xTaskNotify 唤醒 render task → render task 跑 render()(内部 displayBuffer
  //   阻塞等 BUSY 完成) → 完成通知回 loopTask。等待期间每 1s 喂 TWDT
  //   (ActivityManager.cpp:534 的超时轮询范式)。返回即代表跳板页已真实上屏。
  requestUpdateAndWait();

  // [2026-11-10 用户指令] 跳板语义: 首帧可见后立即静默重启(本函数此后不返回)。
  clearNavigationRecord();  // 重启前最后一刻清 RTC navPath: 防 navPath 残留 kNavSettings
                            // 抢跑 reopenType 路由(历史"点手机传书回设置页"bug 同源)
  silentRestart(true);      // 跳过重启前黑刷(屏上保持本页画面直至重启完成) + ESP.restart(), 不返回
}

// 【作用】本页绘制体: 设置同款标题栏(标题=构造传入) + 屏中提示词, 末尾阻塞推屏。
//         由 render task 调用(onEnter 的 requestUpdateAndWait 触发本轮; 本页随即重启,
//         实际只渲染这一次)。
// 【入参】RenderLock&& —— 渲染互斥锁(框架移交; 绘制/推屏期间持锁, 返回后框架回收)。
// 【返回值】无。
void EmptyActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto& metrics = UITheme::getInstance().getMetrics();
  // 作用: drawHeader 画主题标题栏(黑底白字条, 与 SettingsActivity.cpp:780 的设置页标题栏
  //   同几何/同样式: Rect{0, topPadding, 屏宽, headerHeight}); 标题 = 构造传入的 StrId
  //   (如"扫码绑定设备"), 右侧 subtitle 传 nullptr(不画右侧文本)。
  //   注: 标题必须用 I18n::getInstance().get(titleId_) —— tr 宏(I18n.h:39)只接受
  //   枚举常量字面名(展开为 StrId::<常量名>), 不能传 StrId 变量; get() 返回 const char*。
  // [2026-11-11 进书堆闸] 标题双源: titleText_ 非空 = 字符串构造重载(书名) → 直接用串;
  //   否则 = i18n 键构造(StrId) → 经 I18n::get() 取文案。
  const char* headerTitle =
      titleText_.empty() ? I18n::getInstance().get(titleId_) : titleText_.c_str();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, renderer.getScreenWidth(), metrics.headerHeight},
                 headerTitle, /*subtitle=*/nullptr);

  // 作用: drawCenteredText 画屏中提示词(如"正在启动中...")。注意 y 参数语义是文本行 top
  //   (见 FullScreenMessageActivity.cpp:11 的 (screenH-lineHeight)/2 范式), 需扣除行高
  //   才是视觉垂直居中; 第四参 invert 默认 false(黑字, 白底页面正确)。
  const int lineHeight = renderer.getLineHeight(UI_12_FONT_ID);
  renderer.drawCenteredText(UI_12_FONT_ID, (renderer.getScreenHeight() - lineHeight) / 2,
                            I18n::getInstance().get(messageId_));

  // 作用: 阻塞推屏(FAST; 黑基模式下走 LUT_DU_BLACKBASE 差分帧, 无闪)。⚠️ 必须在 render()
  //   内调用 —— 本函数返回后框架即向 loopTask 发"渲染完成"通知, onEnter 随即重启;
  //   漏调本行 = 屏幕从未上屏(首版实测教训, 见文件头)。
  renderer.displayBuffer();
}
