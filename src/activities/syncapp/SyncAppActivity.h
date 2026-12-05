#pragma once

// ===========================================================================
// SyncAppActivity.h — "Sync / App" 二级页
// ---------------------------------------------------------------------------
// 【文件作用】
//   从 HomeActivity 第 5 格(Sync/App)进入的二级菜单页(对应用户截图)。汇总 5
//   个跳转入口 + 1 个 SAVED 凭据只读段 + 1 个版本号只读行:
//     1. Connect Network              -> WifiSelectionActivity
//     2. [Saved Networks]             与首个 ssid 合并到同一行显示(如 "Saved Networks  <ssid>"),
//                                     只读且不可选中; 无已存网络时显示 "Saved Networks  No saved networks"。
//     3..(2+N). <ssid1..ssidN-1>      WIFI_STORE 里其余已存凭据的 ssid, 各占一行, 只读不可选中
//     (3+N).   Phone Transfer         -> PhonePushActivity(已存在的 6 格入口)
//     (4+N).   Computer Transfer      -> CrossPointWebServerActivity(文件传输)
//     (5+N).   Other Transfer Methods 占用行: 点击显示 FullScreenMessage "Coming soon"
//     (6+N).   App Download / Pairing / Bluetooth Setup -> VRCodeActivity(扫码配网页)
//     (7+N).   System Update          信息行, 右值列显示 CROSSPOINT_VERSION
//
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <functional>         → std::function<void()> (行级 onConfirm 回调)
//   <string>             → std::string (每行 title/value)
//   <vector>             → std::vector<SyncAppRow> (扁平列表模型)
//   "Activity.h"         → Activity 基类: onEnter/onExit/loop/render(RenderLock&&) 等虚函数;
//                          GfxRenderer& renderer / MappedInputManager& mappedInput 引用;
//                          requestUpdate()/requestUpdateAndWait() 触发重绘。
//   "ButtonNavigator.h"  → ButtonNavigator (封装物理按键 -> 选区切换 onNext/onPrevious 回调)。
// ===========================================================================

#include <functional>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

// 单行类型: Action(可点跳转) / SsidDisplay(ssid 只读, 不可选中) / Info(标题+右值)
enum class SyncAppRowType {
  Action,         // 可点击, 触发 onConfirm
  SsidDisplay,    // 已存 ssid 行(含 "Saved Networks" 合并标签行), 只读且不可选中, 无跳转
  Info,           // 信息行: 标题 + 右对齐值列(如版本号), 不可交互
};

// 单行模型: 渲染/输入都消费这一份, 不再分支渲染多种结构
struct SyncAppRow {
  SyncAppRowType type;
  std::string title;
  std::string value;  // 仅 Info 行使用, 其它行留空
  std::function<void()> onConfirm;  // 仅 Action 行使用, 其它行留 nullptr
};

class SyncAppActivity final : public Activity {
  ButtonNavigator buttonNavigator;

  // 扁平行模型(buildRows() 一次性装填; 顺序与截图自上而下对齐)
  std::vector<SyncAppRow> rows_;
  // 当前选中 index; 仅指向 Action 行, 见 nextSelectable()/prevSelectable()
  int selected_ = 0;

  void buildRows();
  // 在 rows_ 中找下一个/上一个 Action 行(用于上下键循环 / 初次进入定位)。
  // 返回该 Action 行的下标; 若不存在则返回 0(ssid/Info 行同时不阻塞输入)。
  int nextSelectable(int from) const;
  int prevSelectable(int from) const;
  // 渲染某一行(由 render() 循环调用); 子函数以减小 render 体积。
  void drawRow(const SyncAppRow& row, int index, int y, int rowH, int x, int rowTextY,
               int textFontId) const;

 public:
  // 【作用】构造 SyncAppActivity 实例, 只需把名字 + renderer/mappedInput 透传给基类。
  //   真正的列表内容在 onEnter() 才装填(保证 onEnter 重入时与 NVS 同步)。
  // 【入参】renderer/mappedInput —— 框架注入的渲染器与输入映射器引用, 透传基类。
  // 【返回值】无(构造函数)。
  explicit SyncAppActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("SyncApp", renderer, mappedInput) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;
};
