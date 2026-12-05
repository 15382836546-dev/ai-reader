// ===========================================================================
// SavedNetworksActivity.cpp — "Saved Networks" 已连接成功过的 Wi-Fi 列表页实现
// ---------------------------------------------------------------------------
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <I18n.h>                   → I18N 单例 I18N.get(StrId) 与 tr() 宏, 返回 const char* 字串指针。
//   <GfxRenderer.h>            → GfxRenderer: clearScreen / drawCenteredText / drawList(GUI) / displayBuffer。
//   <MappedInputManager.h>     → wasPressed(Button::Confirm/Back/Up/Down) / mapLabels() / handleListTouch 依赖的输入。
//   "components/UITheme.h"     → UITheme::getInstance().getMetrics()(topPadding/headerHeight/verticalSpacing/
//                               buttonHintsHeight) 与 GUI 命名空间(drawHeader/drawList/drawButtonHints)。
//   "fontIds.h"                → UI_12_FONT_ID / UI_12_FONT_ID 字体常量。
//   "HalDisplay.h"             → HalDisplay::HALF_REFRESH(半刷, 避免 GC 强波形抹掉底图)。
//   "WifiCredentialStore.h"    → WIFI_STORE 宏: load()/getCredentials()/getLastConnectedSsid()/
//                               setLastConnectedSsid()/addCredential()。
//   "OptionPopup.h"            → OptionPopup::show/handleInput/render/isActive(模态确认弹框)。
//   "util/ButtonNavigator.h"   → ButtonNavigator::onNext/onPrevious/nextIndex/previousIndex(上下键循环)。

#include "SavedNetworksActivity.h"

#include <I18n.h>

#include "HalDisplay.h"
#include "MappedInputManager.h"
#include "WifiCredentialStore.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "I18nKeys.h"

void SavedNetworksActivity::onEnter() {
  Activity::onEnter();

  // 重新从 NVS 载入最新凭据(可能由别处刚 recordConnectionSuccess 写入), 再拷贝进本地列表模型。
  WIFI_STORE.load();
  creds_ = WIFI_STORE.getCredentials();  // 小量(≤8 条), 直接拷贝即可
  selectedIndex_ = 0;

  requestUpdate();  // 触发首屏渲染
}

void SavedNetworksActivity::drawListFrame() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageW = renderer.getScreenWidth();
  const int pageH = renderer.getScreenHeight();

  // 顶部标题栏: 复用 "Saved Networks" 文案(与 SyncApp 入口一致)
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageW, metrics.headerHeight},
                 tr(STR_SYNC_SAVED_NETWORKS_HEADER));

  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentH = pageH - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing * 2;

  if (creds_.empty()) {
    // 无已存网络: 居中提示(单行长文本, 基线落在屏幕中部)
    renderer.drawCenteredText(UI_12_FONT_ID, pageH / 2, tr(STR_SYNC_NO_SAVED));
  } else {
    // 右值列: 该 ssid 正是 lastConnectedSsid 时标 "Current", 提示"当前下次连接将使用它"。
    const std::string currentSsid = WIFI_STORE.getLastConnectedSsid();
    GUI.drawList(renderer, Rect{0, contentTop, pageW, contentH}, static_cast<int>(creds_.size()), selectedIndex_,
                 [this](int index) { return creds_[index].ssid; },  // 标题 = ssid
                 nullptr,                                           // 无副标题
                 nullptr,                                           // 无图标
                 [this, currentSsid](int index) {
                   return creds_[index].ssid == currentSsid ? tr(STR_CURRENT_NETWORK) : std::string();
                 });
  }

  // 底部按钮提示: Back / Select / Left / Right
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void SavedNetworksActivity::showSwitchPopup() {
  if (selectedIndex_ < 0 || selectedIndex_ >= static_cast<int>(creds_.size())) return;

  // 按值捕获, 避免回调时 selectedIndex_ 已被改动导致选错网络。
  const std::string ssid = creds_[selectedIndex_].ssid;
  const std::string pwd = creds_[selectedIndex_].password;
  char title[64];
  snprintf(title, sizeof(title), tr(STR_SWITCH_TO_QUESTION), ssid.c_str());

  // 选项: [Switch, Cancel] —— 走 i18n (STR_CONFIRM/STR_CANCEL)。
  const char* options[] = {tr(STR_CONFIRM), tr(STR_CANCEL)};

  // 【作用】OptionPopup::show(const char* titleStr, const char* const* options, int, int, onSelect)
  //   弹框激活后, loop() 把输入交给 popup.handleInput; 选中 / Confirm 触发本 onSelect 回调。
  //   idx==0(Switch): 把该网络设为"下次连接优先使用的凭据"(仅更新 NVS, 不立即断线重连), 然后 finish()。
  //   idx==1(Cancel)/Back/弹框外点击: 关闭弹框, 留在列表。
  popup.show(title, options, 2, 0, [this, ssid, pwd](int idx) {
    if (idx == 0) {
      // 确认切换: 更新 NVS 记录(用户 2026-08-31 澄清 = 仅更新, 不断线)。
      WIFI_STORE.setLastConnectedSsid(ssid);
      WIFI_STORE.addCredential(ssid, pwd);  // 确保仍在列表(本应已存在, 双保险)
      finish();                             // 返回 SyncApp, 触发其 requestUpdate 重绘
    }
    // idx==1: 取消, 无操作, 弹框已关闭, 留在列表
  });

  requestUpdate();
}

void SavedNetworksActivity::loop() {
  // 弹框激活: 输入全部交给 OptionPopup 处理(选中/取消都由其内部维护 active 与回调)。
  if (popup.isActive()) {
    popup.handleInput(mappedInput, [this] { requestUpdate(); });
    return;
  }

  // Back -> 返回 SyncApp
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    finish();
    return;
  }

  // 无已存网络: 仅 Back 有效(空列表无内容可交互)。
  if (creds_.empty()) {
    return;
  }

  // Confirm -> 弹 "Switch to <ssid>?" 确认框
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    showSwitchPopup();
    return;
  }

  // 触摸: 命中列表项移动高亮(Activated 视为点击 -> 弹框)。
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentH = renderer.getScreenHeight() - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing * 2;
  switch (handleListTouch(selectedIndex_, static_cast<int>(creds_.size()), contentTop, contentH, false)) {
    case ListTouchResult::Activated:
      showSwitchPopup();
      return;
    case ListTouchResult::Consumed:
      return;
    case ListTouchResult::None:
      break;
  }

  // 上下键循环选中
  buttonNavigator.onNext([this] {
    selectedIndex_ = ButtonNavigator::nextIndex(selectedIndex_, static_cast<int>(creds_.size()));
    requestUpdate();
  });
  buttonNavigator.onPrevious([this] {
    selectedIndex_ = ButtonNavigator::previousIndex(selectedIndex_, static_cast<int>(creds_.size()));
    requestUpdate();
  });
}

void SavedNetworksActivity::render(RenderLock&&) {
  // 弹框激活: 主动重画列表(底图) + 叠 popup, 不依赖 framebuffer 残留。
  //   【关键·2026-08-31 修复】不能用 OptionPopup::processRender(): 它内部 displayBuffer() 不带参数 = 默认 FULL_REFRESH
  //   -> e-ink GC 强波形 -> 抹掉底图(列表)只留弹框。改为自己分三步: clearScreen -> 重画列表 -> popup.render ->
  //   HALF_REFRESH 半刷上屏(列表 + 弹框一起上, 不走 GC 强波形, 背景不丢)。
  if (popup.isActive()) {
    renderer.clearScreen();
    drawListFrame();
    popup.render(renderer);  // 只画 dialog, 不推屏(推屏由我们自己控制)
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    return;
  }

  // 正常列表渲染
  renderer.clearScreen();
  drawListFrame();
  renderer.displayBuffer();  // 默认刷新(菜单类界面, 与 NetworkModeSelectionActivity 一致)
}
