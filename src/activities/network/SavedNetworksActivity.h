#pragma once

// ===========================================================================
// SavedNetworksActivity.h — "Saved Networks" 已连接成功过的 Wi-Fi 列表页
// ---------------------------------------------------------------------------
// 【文件作用】
//   从 SyncAppActivity 的 "Saved Networks" 入口进入。展示所有"连接成功过"的 Wi-Fi
//   (即 WIFI_STORE 里 savednetworklist 中的凭据), 支持上下键/触摸选中, 按 Confirm
//   弹出 OptionPopup "Switch to <ssid>?", 选 Switch 仅更新 NVS 记录
//   (setLastConnectedSsid + 确保 addCredential), 不立即断线重连 —— 下次连接优先用此 cred。
//
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <string>             → std::string(标题 / 选项 / 拼接用)。
//   <vector>             → std::vector<WifiCredential>(凭据拷贝, 列表渲染用)。
//   "activities/Activity.h"   → Activity 基类: onEnter/loop/render(RenderLock&&)/finish()/
//                               requestUpdate()/wasPressed()/handleListTouch()。
//   "components/OptionPopup.h"→ OptionPopup: show()/handleInput()/render()/isActive() —— 模态确认弹框。
//   "util/ButtonNavigator.h"  → ButtonNavigator: onNext/onPrevious(上/下键循环选中)。
//   "WifiCredentialStore.h"    → WifiCredential 结构 + WIFI_STORE 宏(getCredentials/load/
//                               getLastConnectedSsid/setLastConnectedSsid/addCredential)。
// ===========================================================================

#include <string>
#include <vector>

#include "activities/Activity.h"
#include "components/OptionPopup.h"
#include "util/ButtonNavigator.h"
#include "WifiCredentialStore.h"

class SavedNetworksActivity final : public Activity {
 public:
  // 【作用】构造 SavedNetworksActivity 实例, 仅透传 name + renderer/mappedInput 给基类。
  // 【入参】renderer/mappedInput —— 框架注入的渲染器与输入映射器引用。
  // 【返回值】无(构造函数)。
  explicit SavedNetworksActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("SavedNetworks", renderer, mappedInput) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  ButtonNavigator buttonNavigator;
  OptionPopup popup;  // "Switch to <ssid>?" 确认弹框

  std::vector<WifiCredential> creds_;  // 拷贝自 WIFI_STORE, 列表渲染用(小量, ≤8 条)
  int selectedIndex_ = 0;             // 当前高亮行

  // 【作用】画 header + 列表 + 底部按钮提示, 不含 clearScreen / displayBuffer(由 render 负责推屏)。
  //   creds_ 为空时改为居中提示 "No saved networks"。列表右值列对该 ssid == lastConnectedSsid 的行标 "Current"。
  // 【入参】无(读 this->creds_ / selectedIndex_ / WIFI_STORE)。【返回值】无(直接绘制到帧缓冲)。
  void drawListFrame();

  // 【作用】对当前选中行弹出 "Switch to <ssid>?" OptionPopup(选项 [Switch, Cancel])。
  //   选 Switch -> setLastConnectedSsid + addCredential(仅更新 NVS, 不立即重连)后 finish() 返回 SyncApp;
  //   选 Cancel / Back / 点击弹框外 -> 关闭弹框, 留在列表。
  // 【入参】无(读 this->selectedIndex_ / creds_)。【返回值】无(仅弹框, 结果在 onSelect 回调里处理)。
  void showSwitchPopup();
};
