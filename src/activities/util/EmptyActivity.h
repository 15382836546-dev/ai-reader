#pragma once
#include <I18n.h>  // StrId 枚举 + I18n::getInstance().get(StrId)(I18n.h:39 的 tr 宏展开本体; 本页标题/提示词经构造传入 StrId 运行时取文案)

#include <string>  // [2026-11-11 进书堆闸] std::string —— 字符串标题构造重载(标题=书名, 动态内容非 i18n 键)

#include "activities/Activity.h"

// ============================================================================
// EmptyActivity.h —— "启动中"跳板页(设置入口静默重启专用, 2026-11-10)
//
// 【背景】设置页的传书/扫码/系统更新等入口点击后走"静默重启"(重内存事件给全新堆),
//         原实现原地弹 toast 再重启: 按下后屏幕停在设置页 ~1.7s 才跳走, 用户无法区分
//         "没按上"和"正在跳转"(用户指令: "这样子按了的时候就很久")。
//
// 【本页职责】设置入口写好 NVS reopenType 后 replaceActivity(EmptyActivity(标题)):
//   1. render() 画"设置同款标题栏(标题=外部传入) + 屏中『正在启动中』"并 displayBuffer
//      阻塞推屏 —— 用户按下后 ~0.5s 内即有界面反馈;
//   2. onEnter 的 requestUpdateAndWait 等到上屏完成后, 立即 clearNavigationRecord() +
//      silentRestart(true) —— 屏幕保持本页画面直至重启完成(跳过重启前黑刷), 重启后由
//      main.cpp 按 reopenType 路由进目标页。
//
// 【调用链】SettingsActivity 7 个入口 case → ActivityManager::replaceActivity(本页)
//          → 本页 onEnter → silentRestart(true) → ESP.restart() → main.cpp setup()
//          Silent 路由(reopenType 3/4/5/14/15/16/17)。
// 【注意】本页是跳板, onEnter 内不返回; loop() 永远不会被调度到。
// ============================================================================

class EmptyActivity final : public Activity {
 public:
  // 【作用】构造"启动中"跳板页: 只保存标题/提示词的 StrId, 绘制在 onEnter 完成。
  // 【入参】renderer / mappedInput —— 透传给 Activity 基类(与其它 Activity 构造同序);
  //         titleId —— 标题栏标题文案(外部传入, 如扫码绑定设备入口传 STR_HOME_SCAN_QR);
  //         messageId —— 屏中提示词文案(默认 STR_STARTING_UP="正在启动中...")。
  // 【返回值】无(构造函数)。
  EmptyActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, StrId titleId,
                StrId messageId = StrId::STR_STARTING_UP);

  // [2026-11-11 进书堆闸] 字符串标题构造重载。
  //  【作用】同上, 但标题栏显示【动态字符串】而非 i18n 键 —— 进书堆闸触发时标题=书名
  //          (书名是每本书不同的动态内容, 不是文案表里的固定键)。
  //  【入参】title —— 标题栏标题字符串(如 "d11" / "三体"; 调用方保证 UTF-8); 其余同上。
  //  【返回值】无(构造函数)。
  EmptyActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const std::string& title,
                StrId messageId = StrId::STR_STARTING_UP);

  // 【作用】等首帧上屏后触发静默重启(clearNavigationRecord + silentRestart(true),
  //         内部 ESP.restart() 不返回)。绘制本身在 render()(见下), 本函数只负责
  //         requestUpdateAndWait 阻塞等 render task 完成"绘制+推屏"再重启 —— 保证
  //         用户先看到"正在启动中"跳板页, 屏幕才被重启。
  // 【入参】无。【返回值】无(不返回)。
  void onEnter() override;

  // 【作用】本页绘制体(框架渲染管线入口): render task 每轮调用, 画设置同款标题栏 +
  //         屏中提示词后 renderer.displayBuffer() 阻塞推屏。⚠️ 推屏只能发生在 render()
  //         内 —— 本框架的 displayBuffer 由各 Activity 的 render 实现自行调用(基类默认
  //         空实现 Activity.h:96 不推屏); 此前版本把绘制放 onEnter、render 留空, 结果
  //         render task 空渲染无人推屏 → 屏幕从未更新就重启(2026-11-10 实测根因)。
  // 【入参】RenderLock&& —— 渲染互斥锁(框架移交, 本实现不需要额外锁操作)。
  // 【返回值】无。
  void render(RenderLock&&) override;

 private:
  StrId titleId_;    // 标题栏标题文案键(构造传入; 取文案须用 I18n::get(titleId_), tr 宏只收常量名)
  StrId messageId_;  // 屏中提示词文案键(构造传入, 默认"正在启动中...")
  // [2026-11-11 进书堆闸] 字符串标题(字符串构造重载传入)。非空时 render 优先用它画标题,
  // titleId_ 仅在本串为空时生效 —— 两构造重载共用同一 render, 以此区分"i18n 键标题"与
  // "动态书名标题"。生命周期: 本页构造到重启仅数秒, 串随对象销毁, 无悬空风险。
  std::string titleText_;
};
