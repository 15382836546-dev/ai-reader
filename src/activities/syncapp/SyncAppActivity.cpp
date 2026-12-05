// ===========================================================================
// SyncAppActivity.cpp — "Sync / App" 二级页实现
// ---------------------------------------------------------------------------
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <GfxRenderer.h>            → GfxRenderer 渲染器: clearScreen / drawText / drawRoundedRect /
//                                 fillRoundedRect / getTextWidth / getLineHeight / getScreenWidth /
//                                 getScreenHeight / displayBuffer / Color 枚举(White/Black)。
//   <I18n.h>                   → I18N 单例 I18N.get(StrId) 与 tr() 宏, 返回 const char* 字串指针。
//   <algorithm>                → std::find_if(定位第一个 Action 行)。
//   "components/UITheme.h"     → UITheme::getInstance(): getMetrics() 拿 ThemeMetrics(topPadding /
//                                 headerHeight / verticalSpacing / buttonHintsHeight /
//                                 contentSidePadding); GUI 宏 = UITheme::getInstance().getTheme(),
//                                 暴露 drawHeader / drawButtonHints / drawList 等主题方法。
//   "fontIds.h"                → UI_12_FONT_ID / UI_12_FONT_ID 字体常量。
//   "MappedInputManager.h"     → wasPressed(Button::Confirm/Back); mapLabels(...) 把物理按键
//                                 顺序重排成 4 个机位标签。
//   "WifiCredentialStore.h"    → WIFI_STORE 宏 (WifiCredentialStore::getInstance()), 提供
//                                 load() / getCredentials() 取已存凭据(线程安全, NVS 后端)。
//   "PhonePushActivity.h"            → PhonePushActivity(renderer, mappedInput) —— SyncApp
//                                 内部"Phone Transfer"行跳转目标。
//   "AppGuideActivity.h"               → AppGuideActivity(renderer, mappedInput, headerTitle, step1, step2, qrPayload) —
//                                 通用二维码指南页, 用于"App Guide"单条整合入口(用户 2026-08-24
//                                 把原 "App Download" / "Device Pairing" / "Bluetooth Setup" 三条
//                                 合并为一行; 截图版布局: 顶部标题栏 + 中部编号步骤 + 大块 QR code + 底部 Back)。
//   "VRCodeActivity.h"             → VRCodeActivity(renderer, mappedInput) ——
//                                 原单条入口的目标; 现 App Guide 行跳 AppGuideActivity,
//                                 VRCodeActivity 仅保留 include(若库内有别的引用不破坏)。
//   "network/CrossPointWebServerActivity.h"
//                              → CrossPointWebServerActivity(renderer, mappedInput) ——
//                                 "Computer Transfer"行目标。
//   "util/FullScreenMessageActivity.h"
//                              → FullScreenMessageActivity(renderer, mappedInput, msg, style) ——
//                                 "Other Transfer Methods"行占位行为目标。
//   "SystemUpdateActivity.h"   → SystemUpdateActivity(renderer, mappedInput) ——
//                                 "System Update"行目标(升级界面: 查更新/下载/重试)。
// ===========================================================================

#include "SyncAppActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>

#include <algorithm>

#include "MappedInputManager.h"
#include "WifiCredentialStore.h"
#include "activities/network/WifiSelectionActivity.h"   // WifiSelectionActivity(renderer, mappedInput, autoConnect=false)
#include "activities/network/SavedNetworksActivity.h"     // SavedNetworksActivity(renderer, mappedInput) —— "Saved Networks" 可点入口目标
#include "components/UITheme.h"
#include "fontIds.h"
#include "activities/phonepush/PhonePushActivity.h"               // PhonePushActivity(renderer, mappedInput)
#include "activities/syncapp/PhoneTransferActivity.h"              // PhoneTransferActivity(renderer, mappedInput) —— 手机扫码传书(QR + Web 服务)
#include "activities/vrcode/VRCodeActivity.h"                     // VRCodeActivity(renderer, mappedInput)
#include "activities/network/CrossPointWebServerActivity.h"       // CrossPointWebServerActivity(renderer, mappedInput)
#include "activities/util/FullScreenMessageActivity.h"            // FullScreenMessageActivity(renderer, mappedInput, msg, style)
#include "activities/syncapp/OtherTransferActivity.h"               // OtherTransferActivity(renderer, mappedInput) —— "Other Transfer Methods" 行进入的传书指南页(Wi-Fi + TF 卡 两步步骤, 顶部 BOLD 12pt AP 状态行)
#include "activities/syncapp/SystemUpdateActivity.h"              // SystemUpdateActivity(renderer, mappedInput)
#include "activities/sdfileble/SdFileBleActivity.h"                // SdFileBleActivity(renderer, mappedInput) —— "SD Bluetooth Transfer" 行目标
#include "activities/syncapp/AppGuideActivity.h"                  // AppGuideActivity(renderer, mappedInput, headerTitle, step1, step2, qrPayload) —— 3 个新的入口行目标
#include "util/DeviceUtils.h"                                     // DeviceUtils::getSerialNumber()  —— AppGuideActivity 的 QR payload

// 【作用】行高 60px, 与 SettingsActivity 的 kSettingsRowHeight=60 保持一致, 便于视觉对齐两个层级页;
//         单色文字 12pt(UI_12); 选中行 fill 黑底+白字反白, 未选行纯黑字无边框(详见 drawRow)。
namespace {
constexpr int kSyncAppRowHeight = 60;
constexpr int kSyncAppRowFont = UI_12_FONT_ID;
constexpr int kSyncAppCornerRadius = 6;
}  // namespace

int SyncAppActivity::nextSelectable(int from) const {
  // 【作用】从 from 起向右查找下一个可交互行(Action 类型); 找不到时回到 from。
  //   buildRows() 至少装一个 Action(Connect Network), 故总能返回有效下标。
  for (size_t i = static_cast<size_t>(from) + 1; i < rows_.size(); ++i) {
    if (rows_[i].type == SyncAppRowType::Action) return static_cast<int>(i);
  }
  return from;
}

int SyncAppActivity::prevSelectable(int from) const {
  // 【作用】从 from 起向左查找上一个可交互行; 找不到时回到 from。语义与 nextSelectable 镜像。
  for (int i = from - 1; i >= 0; --i) {
    if (rows_[static_cast<size_t>(i)].type == SyncAppRowType::Action) return i;
  }
  return from;
}

void SyncAppActivity::buildRows() {
  rows_.clear();

  // 1. Connect Network (Action) —— 跳 WifiSelectionActivity, 显式传 autoConnect=false
  //   (用户 2026-08-22 要求: 进入 Wi-Fi 页时不要自动连历史 ssid; 完全由用户在列表内点)。
  rows_.push_back({SyncAppRowType::Action, tr(STR_SYNC_CONNECT_NETWORK), "", [this] {
    startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput, /*autoConnect=*/false),
                           [this](const ActivityResult&) { requestUpdate(); });
  }});

  // 2. Saved Networks (Action) —— 跳 SavedNetworksActivity, 展示所有已成功连接过的 Wi-Fi 并支持选中切换。
  //   用户 2026-08-31 要求: 不再把各 ssid 平铺成只读行, 而是整段收进一个可点入口,
  //   进入后才是"已连接成功过的 Wi-Fi 列表"(可选中 / 确认切换 / 返回)。
  rows_.push_back({SyncAppRowType::Action, tr(STR_SYNC_SAVED_NETWORKS_HEADER), "", [this] {
    startActivityForResult(std::make_unique<SavedNetworksActivity>(renderer, mappedInput),
                           [this](const ActivityResult&) { requestUpdate(); });
  }});

  // (3+N). Phone Transfer (Action) —— 跳 PhoneTransferActivity(手机扫码传书: QR code + Web 服务)
  //   用户 2026-08-31 要求: Sync/App 的 "Phone Transfer" 行进入专用二维码界面,
  //   参考 OtherTransferActivity 截图布局(步骤 + 注意事项 + 大块 QR), 功能与 CrossPointWebServerActivity
  //   一致(启动 HTTP/WebSocket/WebDAV 服务), 但 UI 以手机扫码为中心。
  rows_.push_back({SyncAppRowType::Action, tr(STR_SYNC_PHONE_TRANSFER), "", [this] {
    startActivityForResult(std::make_unique<PhoneTransferActivity>(renderer, mappedInput),
                           [this](const ActivityResult&) { requestUpdate(); });
  }});

  // (4+N). Computer Transfer (Action) —— 跳 CrossPointWebServerActivity (Computer transfer)
  rows_.push_back({SyncAppRowType::Action, tr(STR_SYNC_COMPUTER_TRANSFER), "", [this] {
    startActivityForResult(std::make_unique<CrossPointWebServerActivity>(renderer, mappedInput,true),
                           [this](const ActivityResult&) { requestUpdate(); });
  }});

  // (5+N). Other Transfer Methods (Action) —— 当前未接视频中其它传书方式(USB/SD/邮件等),
  //   占位行为: 点击弹 FullScreenMessage 提示(STR_SYNC_OTHER_METHODS)。
  rows_.push_back({SyncAppRowType::Action, tr(STR_SYNC_OTHER_METHODS), "", [this] {
    startActivityForResult(std::make_unique<FullScreenMessageActivity>(renderer, mappedInput,
                                                                       std::string(tr(STR_SYNC_OTHER_METHODS)),
                                                                       EpdFontFamily::REGULAR),
                           [this](const ActivityResult&) { requestUpdate(); });
  }});

  // (6+N). App Guide (Action) —— 把原 "App Download" / "Device Pairing" / "Bluetooth Setup"
  //   三条入口整合为单条一行, 避免列表过长(用户 2026-08-24 要求整合成一行)。
  //   点击后跳 AppGuideActivity, 二维码使用设备序列号(DeviceUtils::getSerialNumber()),
  //   手机 App 扫码即识别本机并完成绑定 / 蓝牙配对; 步骤文案涵盖"下载 App + 扫码绑定 + 联网配置"。
  //   标签字符串走字面量英文(与本工程"短静态英文不强制 i18n"惯例一致, 也避开
  //   不重新跑 gen_i18n.py 就能加 StrId 的限制——新 StrId 不进 I18nKeys.h / I18nStrings.cpp
  //   会读到偏移表里未填充的位置 = 内存越界风险)。
  rows_.push_back({SyncAppRowType::Action, tr(STR_APP_GUIDE), "", [this] {
    startActivityForResult(
        std::make_unique<AppGuideActivity>(renderer, mappedInput,
                                            /*headerTitle=*/tr(STR_APP_GUIDE),
                                            /*stepOne=*/tr(STR_SCAN_QR_DOWNLOAD_APP),
                                            /*stepTwo=*/tr(STR_TAP_PLUS_QR_BIND),
                                            /*qrPayload=*/"https://ai-reader.com.cn/download/#/"),
        [this](const ActivityResult&) { requestUpdate(); });
  }});

  // (7+N). System Update (Action) —— 跳 SystemUpdateActivity(升级界面: 查更新/下载/重试)。
  //   用户 2026-08-24 要求: 点击即进入升级界面, 故改为可交互 Action 行。
  rows_.push_back({SyncAppRowType::Action, tr(STR_SYNC_SYSTEM_UPDATE), "", [this] {
    // startActivityForResult 而非 replaceActivity: 子 Activity Back 后回到本 SyncApp 页,
    // 保留栈而非替换; 与 Connect Network / Phone Transfer 等跳转风格保持一致。
    startActivityForResult(std::make_unique<SystemUpdateActivity>(renderer, mappedInput),
                           [this](const ActivityResult&) { requestUpdate(); });
  }});

  // (8+N). SD Bluetooth Transfer (Action) —— 跳 SdFileBleActivity: 手机经蓝牙下发指令打开 SD 卡文件夹,
  //   设备枚举目录内容(文件名/是否目录/大小)切片 notify 回手机。标签走字面量英文(与 "App Guide" 同惯例,
  //   避开不重新跑 gen_i18n.py 就能加 StrId 的限制)。
  rows_.push_back({SyncAppRowType::Action, tr(STR_SD_BT_TRANSFER), "", [this] {
    // 用 startActivityForResult(而非 replaceActivity): 子 Activity Back 后回到本 SyncApp 页, 保留栈。
    startActivityForResult(std::make_unique<SdFileBleActivity>(renderer, mappedInput),
                           [this](const ActivityResult&) { requestUpdate(); });
  }});
}

void SyncAppActivity::onEnter() {
  Activity::onEnter();

  // 【2026-08-13 线程安全铁律】WIFI_STORE.load() 走 NVS(内部 flash, 不依赖 SD 卡),
  //   在主线程上调用是安全的(见 PhonePushActivity.cpp:610 注释)。
  //   作用: 重新从 NVS("crosspoint"/"wifi")载入凭据 JSON, 之后 buildRows() getCredentials() 才能读到最新。
  WIFI_STORE.load();

  buildRows();

  // 默认选中 = 列表中第一个 Action 行(必存在, 见 Connect Network)。
  const auto it = std::find_if(rows_.begin(), rows_.end(),
                                [](const SyncAppRow& r) { return r.type == SyncAppRowType::Action; });
  selected_ = (it == rows_.end()) ? 0 : static_cast<int>(it - rows_.begin());

  requestUpdate();
}

void SyncAppActivity::loop() {
  // Back 键返 Home(与 HomeActivity 的"从 Sync/App 进来, 一键回 Home"体验对齐)
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    onGoHome();
    return;
  }

  // Confirm 触发当前 Action 行; ssid / Info 行都不是 Action, 忽略。
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    if (selected_ >= 0 && static_cast<size_t>(selected_) < rows_.size() &&
        rows_[selected_].type == SyncAppRowType::Action && rows_[selected_].onConfirm) {
      rows_[selected_].onConfirm();
    }
    return;
  }

  // 上下循环到下一个 / 上一个 Action 行 (skip ssid / Info)
  buttonNavigator.onNext([this] {
    const int target = nextSelectable(selected_);
    if (target != selected_) {
      selected_ = target;
      requestUpdate();
    }
  });
  buttonNavigator.onPrevious([this] {
    const int target = prevSelectable(selected_);
    if (target != selected_) {
      selected_ = target;
      requestUpdate();
    }
  });
}

// 画一条 SyncAppRow. 调用方已经算好 (y, x, rowTextY, rowH) 与字体常量。
// 入口约定: rowTextY 是本行文本基线 y (行垂直居中后), textFontId 是普通 Action/Ssid/Info 行字体。
void SyncAppActivity::drawRow(const SyncAppRow& row, const int index, const int y, const int rowH, const int x,
                               const int rowTextY, const int textFontId) const {
  const int pageWidth = renderer.getScreenWidth();

  if (row.type == SyncAppRowType::Action) {
    const bool selected = (index == selected_);
    if (selected) {
      // 选中: 黑底 + 圆角矩形 + 文字反白(继承首页 6 格菜单选中态风格)
      renderer.fillRoundedRect(0, y, pageWidth, rowH, kSyncAppCornerRadius, Color::Black);
      // drawText(fontId, x, y, text, black=true → 画黑字); black=false 为白字
      renderer.drawText(textFontId, x, rowTextY, row.title.c_str(), false);
    } else {
      // 未选: 纯黑字(去掉默认线框); 选中态由上方黑底反白标识
      renderer.drawText(textFontId, x, rowTextY, row.title.c_str(), true);
    }
    return;
  }

  if (row.type == SyncAppRowType::SsidDisplay) {
    // ssid 只读: 与 Action 同行字号(UI_12), 不画选中态; 字色黑。
    renderer.drawText(textFontId, x, rowTextY, row.title.c_str(), true);
    return;
  }

  if (row.type == SyncAppRowType::Info) {
    // Info 行: 左 title + 右 value, 都是同字号黑字。不可选中。
    renderer.drawText(textFontId, x, rowTextY, row.title.c_str(), true);
    if (!row.value.empty()) {
      const auto& theme = UITheme::getInstance();
      const auto metrics = theme.getMetrics();
      const int rightPad = metrics.contentSidePadding + 8;
      const int valW = renderer.getTextWidth(textFontId, row.value.c_str());
      renderer.drawText(textFontId, pageWidth - rightPad - valW, rowTextY, row.value.c_str(), true);
    }
    return;
  }
}

void SyncAppActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const auto& theme = UITheme::getInstance();
  const auto metrics = theme.getMetrics();

  // Header: "Sync / App" 居中
  GUI.drawHeader(renderer,
                 Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                 tr(STR_SYNC_APP_TITLE), nullptr);

  // 列表绘制区域: header 下方到 button hint 上方
  const int listTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int listHeight = pageHeight - listTop - metrics.buttonHintsHeight - metrics.verticalSpacing * 2;
  const int textX = metrics.contentSidePadding + 8;  // 文字左内缩

  // 逐行渲染(扁平模型)
  const int visibleEnd =
      std::min(static_cast<int>(rows_.size()), (listHeight > 0 ? listHeight / kSyncAppRowHeight + 1 : 1));

  for (int i = 0; i < visibleEnd; ++i) {
    const auto& row = rows_[static_cast<size_t>(i)];
    const int y = listTop + i * kSyncAppRowHeight;
    // 行文本基线在视觉高度上垂直居中: 行高 60, 字号行高 + 上下各凑。
    //   所有行统一使用 kSyncAppRowFont(UI_12), 含 "Saved Networks" 合并行(用户 2026-08-24 要求同字号)。
    const int fontLineH = renderer.getLineHeight(kSyncAppRowFont);
    const int textY = y + (kSyncAppRowHeight - fontLineH) / 2;
    drawRow(row, i, y, kSyncAppRowHeight, textX, textY, kSyncAppRowFont);
  }

  // [2026-11-14 e39p1_touch] 本页 buttonNavigator.onNext/onPrevious 确实支持左右导航,
  //   之前只画 Back/Select 两格(注释写"其它两键空")属于漏显示: 按"支持哪个操作就
  //   显示哪个提示词"补齐 Left/Right, 点提示词经 wasHintBarTap 合成 NavNext/NavPrevious。
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}
