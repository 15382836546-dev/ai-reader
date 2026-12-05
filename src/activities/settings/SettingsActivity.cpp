#include "SettingsActivity.h"

#include <Arduino.h>     // [2026-12-01 取证插桩] millis() —— 本文件此前未用过, 显式引入不靠传递包含
#include <BoardConfig.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <SdCardFont.h>  // [2026-12-01 取证补桩] sdFontDebug* —— 每帧绘制态字形 miss(SD 读)计数, 与 RBPP 同款
#include <esp_heap_caps.h>  // [2026-12-01 字形预取] heap_caps_get_largest_free_block —— 预取前的堆闸门

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

// [2026-09-05] BootPasswordActivity.h 已移除: 开机密码改为设置页内部弹框(bootPwdPad_),
//   背景保留设置列表。该 Activity 文件暂留 src/ 但无引用(孤儿, 可后续删除)。
#include "ButtonRemapActivity.h"
#include "ClearCacheActivity.h"
#include "CrossPointSettings.h"
#include "FactoryResetActivity.h"  // [2026-10-26] 恢复出厂设置执行页(删除+自动重启)
#include "LanguageSelectActivity.h"  // [2026-09-10] 语言设置入口(EN/ZH/JP 三选)
#include "activities/util/EmptyActivity.h"  // [2026-11-10] "启动中"跳板页: 传书/扫码/更新入口点击后 replace 打开, 首帧上屏后由其 onEnter 触发静默重启
// [2026-11-19 隐藏] 语音转文字入口已从设置列表移除(SettingsList.h 同步注释), 本 include
//   一并注释; 恢复方法 = 取消本行与下方 case SettingAction::VoiceToText 的注释。
// #include "activities/util/VoiceRecorderActivity.h"  // VoiceRecorderActivity(renderer, input) —— 语音转文字入口页
#include "MappedInputManager.h"
#include "RecentBooksStore.h"  // RECENT_BOOKS.loadFromFile() —— 清除缓存返回后重新加载最近阅读(2026-09-08)
#include "SettingsList.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/IntervalSelectionActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "SilentRestart.h"  // [2026-09-20] 导航记录: recordNavigation() / kNav* 常量; silentRestart() / transferRestartBudgetReset()
#include "NvsStore.h"       // NvsStore::instance().setReopenFile(type, path): 静默重启前写 reopenType, 供 main.cpp 路由重进对应传书页

// [2026-09-04] 首页 2x2 精简后, 原首页 Scan QR 与 Sync/App 二级页(SyncAppActivity)的 9 个功能
//   迁入设置列表(见 SettingsList.h::getDeviceSettingsList 末尾分组)。下面这些头文件即各跳转目标,
//   路径与构造签名均照搬 SyncAppActivity.cpp:46-60 的 include 段与其 buildRows() 内的调用。
#include "activities/network/CrossPointWebServerActivity.h"   // CrossPointWebServerActivity(renderer, input, autoConnectWifi, computerTransferEntry, startAsHotspot)
#include "activities/network/SavedNetworksActivity.h"          // SavedNetworksActivity(renderer, input)
#include "activities/sdfileble/SdFileBleActivity.h"            // SdFileBleActivity(renderer, input)
#include "activities/syncapp/AppGuideActivity.h"               // AppGuideActivity(renderer, input, headerTitle, step1, step2, qrPayload)
#include "activities/syncapp/PhoneTransferActivity.h"          // PhoneTransferActivity(renderer, input)
#include "activities/syncapp/SystemUpdateActivity.h"           // SystemUpdateActivity(renderer, input)
#include "activities/settings/FontUpdateActivity.h"           // [2026-11-10] FontUpdateActivity(renderer, input, returnNav, listIdx) —— 字体更新入口页
#include "activities/settings/MyFontsActivity.h"              // [2026-11-23] MyFontsActivity(renderer, input) —— 我的字体(激活历史+一键切换)
#include "activities/usbdisk/UsbDiskTransferActivity.h"        // UsbDiskTransferActivity(renderer, input)：独占式 U 盘传书
#include "activities/vrcode/VRCodeActivity.h"                  // VRCodeActivity(renderer, input) —— Scan QR 目标页
#include "util/DeviceUtils.h"                                  // DeviceUtils::getSerialNumber() —— AppGuideActivity 的 QR payload

// [2026-08-13] 设置项行高:比 Lyra 默认(40)略高,给每项上下更多内边距;仅设置界面使用,其它列表不受影响。
// 【2026-08-22 50→60 触发 LyraTheme::drawList 字号升档】LyraTheme::drawList 内部按 rowH ≥ 60 切换
//       列表标题/值列字号 UI_12→NOTOSANS_14(详见 LyraTheme.cpp 列表字号策略注释), 同时值列宽上限
//       200→240。代价: 屏幕高度 552 下可视行从 ~9 行降到 ~7 行, 但可以滚动, 符合用户"Settings
//       文字大一点"的体验诉求。其它子列表(Language/ButtonRemap 等)用默认 40 行高, 不受影响。
constexpr int kSettingsRowHeight = 60;

// [2026-11-11 用户指令移除] 原 drawJumpingToast() helper(静默重启前"正在跳转"toast)已随
//   onExit 低堆静默重启闸门一并删除 —— 设置退出不再重启, 直接弹栈回上一页(Home)。

void SettingsActivity::rebuildSettingsLists() {
  // [2026-08-13] 设备设置界面固定为截图上的 13 项,走独立列表;分类向量已删除。
  allSettings = getDeviceSettingsList();
  currentSettings = &allSettings;
  settingsCount = static_cast<int>(allSettings.size());
}

std::string SettingsActivity::settingValueText(int index) const {
  // 【作用】按设置项类型返回其"值列"文本(右侧显示), 与 LyraTheme::drawList 的 rowValue lambda 一致;
  //   不做截断(截断在 drawSettingsList 内按字号做); 空串表示该项无值列。
  // 【入参】index —— 设置项在 allSettings 中的 0-based 下标。
  // 【返回值】std::string —— 值列文本(ON/OFF / 枚举值 / 分钟数 / 密码状态等); 无值返回空串。
  const auto& setting = (*currentSettings)[index];

  if (setting.type == SettingType::TOGGLE && setting.valuePtr != nullptr) {
    // 布尔开关: 读 SETTINGS 成员指针指向的 0/1 字节, 映射为 On/Off 文案。
    const bool value = SETTINGS.*(setting.valuePtr);
    return value ? tr(STR_STATE_ON) : tr(STR_STATE_OFF);
  }
  if (setting.type == SettingType::ENUM && setting.valuePtr != nullptr) {
    // 枚举(存 SETTINGS): 越界保护 —— 持久化值异常超出枚举范围时返回空, 不越界读 StrId。
    const uint8_t value = SETTINGS.*(setting.valuePtr);
    if (value < setting.enumValues.size()) return I18N.get(setting.enumValues[value]);
    return "";
  }
  if (setting.type == SettingType::ENUM && setting.valueGetter) {
    // 动态枚举(如 Power-off Screen): 经 getter 读 NVS 持久化选项, 无对应 SETTINGS 成员。
    const uint8_t value = setting.valueGetter();
    if (!setting.enumStringValues.empty() && value < setting.enumStringValues.size())
      return setting.enumStringValues[value];
    if (value < setting.enumValues.size()) return I18N.get(setting.enumValues[value]);
    return "";
  }
  if (setting.type == SettingType::VALUE && setting.valuePtr != nullptr) {
    // 数值型(如睡眠超时分钟): 0=禁用 显示为"永不(Never)"; 其余显示对应分钟数。
    if (setting.nameId == StrId::STR_POWER_OFF_TIMER) {
      if (SETTINGS.powerOffTimeoutMinutes == CrossPointSettings::POWER_OFF_TIMEOUT_DISABLED)
        return tr(STR_NEVER);
      char buf[32];
      snprintf(buf, sizeof(buf), tr(STR_SLEEP_TIMER_VALUE_FORMAT),
               static_cast<unsigned int>(SETTINGS.*(setting.valuePtr)));
      return buf;
    }
    return std::to_string(SETTINGS.*(setting.valuePtr));
  }
  if (setting.type == SettingType::ACTION) {
    // 动作型仅"开机密码"有值列: 以 NvsStore 查询结果为准(设/未设), 其余动作(Wi-Fi/改键/清缓存)无值。
    if (setting.nameId == StrId::STR_BOOT_PASSWORD) {
      std::string pwd;
      const bool hasPw = NvsStore::instance().getBootPassword(pwd) && !pwd.empty();
      const StrId pwdStateId = hasPw ? StrId::STR_BOOT_PASSWORD_SET : StrId::STR_BOOT_PASSWORD_DISABLED;
      return I18N.get(pwdStateId);
    }
  }
  return "";
}

void SettingsActivity::drawSettingsList(Rect rect, uint32_t* profTruncMs, uint32_t* profTextMs,
                                        uint32_t* profOtherMs) {
  // 【作用】按 SyncAppActivity 的"选中/显示方式"绘制设置列表:
  //   选中行 = 整行黑底圆角矩形 + 白字反白(fill black + white text, 与 SyncAppActivity::drawRow 选中态一致);
  //   未选行 = 纯黑字、无边框(去掉 LyraTheme::drawList 默认的 1px 线框选中 —— 用户 2026-08-24 要求)。
  //   值列(ON/OFF/枚举值等)右对齐, 选中时同步反白; 保留 drawList 的自动翻页 + 滚动条(13 项可滚动,
  //   选中项始终落在可视页内)。布局坐标刻意复刻 LyraTheme::drawList(同一套 Lyra 常量), 仅替换选中渲染,
  //   文字位置不变。字号沿用 Settings 的 14pt 大字号(2026-08-22 "设置文字大一点", rowH>=60 触发升档)。
  // 【入参】rect —— 列表绘制区(已扣除 header / buttonHints / 上下间距), x=0、width=整屏宽。
  //   [2026-12-01 取证插桩] profTruncMs/profTextMs/profOtherMs —— 三桶耗时出参(RBPP 同款), 可为 nullptr。
  // 【返回值】无(直接绘制到 renderer)。

  // [2026-12-01 取证插桩] 与 RBPP/LyraTheme 同款三桶累计 + 总墙钟, 纯观测零行为差异:
  //   trunc=截断测宽(truncatedText); text=drawText; other=滚动条/选中条/值列文本构建+测宽。
  //   目的: 拆"列表切换慢"里画帧 ~212ms 的去向(设置页文字固定, 预期大头不在本函数)。
  uint32_t profTruncAcc = 0, profTextAcc = 0, profOtherAcc = 0;
  const uint32_t profStartMs = millis();
  int rowsDrawn = 0;
  // 复刻 LyraTheme::drawList 的列表布局常量(与 drawList 同源, 保证文字位置与先前一致)
  constexpr int kContentSidePadding = 20;  // LyraMetrics::values.contentSidePadding
  constexpr int kHPadInSelection = 8;       // LyraTheme 匿名 ns: hPaddingInSelection
  constexpr int kScrollBarWidth = 4;        // LyraMetrics::values.scrollBarWidth
  constexpr int kScrollBarRightOffset = 5;  // LyraMetrics::values.scrollBarRightOffset
  constexpr int kSelectionRadius = 6;       // 与 SyncAppActivity::kSyncAppCornerRadius 一致(整行圆角)
  constexpr int kValueMaxW = 240;           // 14pt 档位值列宽上限(kSettingsRowValueWidth)

  const int rowH = kSettingsRowHeight;
  const int pageItems = (rowH > 0) ? std::max(1, rect.height / rowH) : 1;
  const int totalPages = (settingsCount + pageItems - 1) / pageItems;

  // 滚动条(多页才画, 与 drawList 完全一致)
  if (totalPages > 1) {
    const uint32_t t0 = millis();  // [2026-12-01 取证插桩] 计入 other 桶
    const int scrollAreaHeight = rect.height;
    const int scrollBarHeight = (scrollAreaHeight * pageItems) / settingsCount;
    const int currentPage = selectedSettingIndex / pageItems;
    const int scrollBarY = rect.y + ((scrollAreaHeight - scrollBarHeight) * currentPage) / (totalPages - 1);
    const int scrollBarX = rect.x + rect.width - kScrollBarRightOffset;
    renderer.drawLine(scrollBarX, rect.y, scrollBarX, rect.y + scrollAreaHeight, true);
    renderer.fillRect(scrollBarX - kScrollBarWidth, scrollBarY, kScrollBarWidth, scrollBarHeight, true);
    profOtherAcc += millis() - t0;
  }

  // 字号: 沿用 Settings 的 14pt 大字号(与 drawList 的 useLargeFont 路径一致)
  const int titleFontId = NOTOSANS_14_FONT_ID;
  const int titleLineH = renderer.getLineHeight(titleFontId);

  const int contentWidth = rect.width - (totalPages > 1 ? (kScrollBarWidth + kScrollBarRightOffset) : 1);
  const int textX = rect.x + kContentSidePadding + kHPadInSelection;
  const int textWidth = contentWidth - kContentSidePadding * 2 - kHPadInSelection * 2;

  const int pageStartIndex = listPageStart(selectedSettingIndex, pageItems);
  // [2026-10-14 修正·第二版] Read Ori=PortraitInverted 时, 设置页整体跟随设备方向(标题/按钮一起 180° 旋转),
  //   但列表【功能顺序不倒序】: 仍按 item 0→item N 常规顺序绘制(0 号落在逻辑顶端 rect.y)。
  //   几何依据: GfxRenderer::PortraitInverted 是整屏 180° 旋转(rotateCoordinates: phyX=panelW-1-y, phyY=x);
  //   当设备被用户物理 180° 翻转时, 软件 180° 与物理 180° 互相抵消, 0 号经两次翻转后恰落在用户视觉顶端。
  //   因此"常规顺序绘制"即可同时满足「跟随设备翻转」与「首项=页头在视觉顶端」, 无需在绘制端做镜像。
  for (int i = pageStartIndex; i < settingsCount && i < pageStartIndex + pageItems; ++i) {
    const int itemY = rect.y + (i - pageStartIndex) * rowH;
    const int textY = itemY + (rowH - titleLineH) / 2;
    const bool selected = (i == selectedSettingIndex);

    // 先取值列文本并算宽度(用于标题截断占位)
    // [2026-12-01 取证插桩] 值列文本构建 + trunc + getTextWidth 计入 other 桶(开桶打点到 fillRoundedRect 后)
    const uint32_t tOther0 = millis();
    std::string valueText = settingValueText(i);
    int valueWidth = 0;
    if (!valueText.empty()) {
      valueText = renderer.truncatedText(titleFontId, valueText.c_str(), kValueMaxW);
      valueWidth = renderer.getTextWidth(titleFontId, valueText.c_str()) + kHPadInSelection;
    }
    const int rowTextWidth = textWidth - valueWidth;

    // 选中: 黑底圆角 + 白字(反白); 未选: 纯黑字无边框(与 SyncAppActivity 一致)
    // [2026-09-18 修改] 选中条不再通栏到屏幕左右两缘(用户截图圈出左右贴边部分太宽):
    //   左右各内缩 kContentSidePadding(20, 与 Lyra 列表选中框/文字对齐常量同源), 右侧同时让开滚动条区。
    //   文字位置不变(textX=28): 选中框内左留白 28-20=8px, 与 LyraTheme::drawList 选中框-文字间距一致。
    if (selected) {
      renderer.fillRoundedRect(rect.x + kContentSidePadding, itemY, rect.width - kContentSidePadding * 2, rowH,
                               kSelectionRadius, Color::Black);
    }
    const bool ink = !selected;  // selected→白字(false); 未选→黑字(true)

    const auto itemName = std::string(I18N.get((*currentSettings)[i].nameId));
    profOtherAcc += millis() - tOther0;  // [2026-12-01 取证插桩] other 桶收口

    const uint32_t tTrunc = millis();  // [2026-12-01 取证插桩] trunc 桶
    const auto title = renderer.truncatedText(titleFontId, itemName.c_str(), rowTextWidth);
    profTruncAcc += millis() - tTrunc;

    const uint32_t tText = millis();  // [2026-12-01 取证插桩] text 桶(标题 + 值列两个 drawText)
    renderer.drawText(titleFontId, textX, textY, title.c_str(), ink);

    if (!valueText.empty()) {
      const int valueX = rect.x + contentWidth - kContentSidePadding - valueWidth;
      renderer.drawText(titleFontId, valueX, textY, valueText.c_str(), ink);
    }
    profTextAcc += millis() - tText;
    ++rowsDrawn;
  }

  const uint32_t profTotalMs = millis() - profStartMs;
  // [2026-12-01 取证插桩] 与 RBPP drawList prof 同格式, 便于跨页对照
  LOG_DBG("SET", "drawList prof: rows=%d trunc=%lums text=%lums other=%lums total=%lums", rowsDrawn, profTruncAcc,
          profTextAcc, profOtherAcc, profTotalMs);
  if (profTruncMs) *profTruncMs = profTruncAcc;
  if (profTextMs) *profTextMs = profTextAcc;
  if (profOtherMs) *profOtherMs = profOtherAcc;
}

void SettingsActivity::onEnter() {
  Activity::onEnter();

  // [e39p1 去重影 2026-08-03] 进入设置视为「内容全变」→ 重置窗口化 GC 基准,首帧强制全屏刷新。
  _prevSelIdx = -1;

  rebuildSettingsLists();

  // [导航记录 2026-09-22] 静默重启恢复: focusIndex_>=0 表示应从子页(如 VRCode)恢复回设置,
  //   自动跳转到该列表项(如 Scan QR 那一项), 满足"回到上一页并定位到 listIndex"; 普通进入
  //   focusIndex_==-1, 用默认首项。聚焦索引夹在 [0, settingsCount-1] 防越界。
  if (focusIndex_ >= 0 && settingsCount > 0) {
    selectedSettingIndex = std::min(focusIndex_, settingsCount - 1);
  } else {
    selectedSettingIndex = 0;
  }

  // [2026-12-01 截断缓存扩展到本页] 真机 prof 实证(SET drawList prof): 本页 10 行中文条目名
  //   trunc=100~120ms(画帧 154~180ms 的 65%), 与 SD 浏览页/RBPP 同病根(二分测宽逐字查 SD
  //   字库, 无跨帧缓存)。开启同款生命周期: 懒分配 12 槽(largest>=12KB 闸门, 不过闸静默关闭),
  //   onExit 释放。设置页文字固定, 命中率近 100%。
  renderer.setTruncCacheEnabled(true);

  // Trigger first update
  requestUpdate();
}

void SettingsActivity::onExit() {
  Activity::onExit();

  // [2026-12-01 截断缓存扩展到本页] 离开本页整块释放(堆归零), 与 SD 浏览页/RBPP 同一套规矩。
  renderer.setTruncCacheEnabled(false);
  // [2026-12-01 字形预取·按页生命周期] 用户拍板: 退出本页就把预取的字形缓存归还 ——
  //   与 RBPP/阅读器退出同款(持有 RenderLock 的 onExit 路径, 传 true 强制收割墓碑环,
  //   消除 ~2s 宽限期浮亏); 下次进页/翻页按需重新 prewarm。重置页号让下次进页必然重新预取。
  renderer.releaseSdCardFontCaches(true);
  prewarmedPageStart_ = -1;

  UITheme::getInstance().reload();  // Re-apply theme in case it was changed

  // [2026-11-11 用户指令移除] 原"退出时 largest<50KB → 静默重启回主页"闸门已删除:
  //   退出设置直接弹栈回上一页(主页进入即回 Home, 无重启/无黑闪)。
  //   (EmptyActivity) 路过本 onExit 不再有低堆检查可抢跑)。
}

void SettingsActivity::loop() {
  // [2026-09-04 → 2026-10-14 修正] 弹框/数字键盘与列表导航现在都在设备真实方向下工作: 设置页已跟随设备
  //   翻转, optionPopup / bootPwdPad 内部经 tapToLogical 读到的触摸坐标与翻转后的绘制空间一致, 无需再临时
  //   切到 Portrait 对齐(此前强制正立的特例已撤销)。
  if (optionPopup.handleInput(mappedInput, [this] { requestUpdate(); })) return;

  // [2026-09-05] 开机密码数字弹框: 模态, 激活时吞掉全部按键(必须置于列表导航之前)。
  if (bootPwdPad_.handleInput(mappedInput, [this] { requestUpdate(); })) return;

  // [2026-08-04] 单页扁平列表:不再有分类 tab。selectedSettingIndex 为 0-based,覆盖 allSettings 全量设置项。
  // Confirm 直接切换当前项;Back 一律保存并直接返回主页(不再先回首项);上下/滑动在一个连续列表内移动(由 drawList 自动分页/滚动)。
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    toggleCurrentSetting();
    requestUpdate();
    return;
  }

  // [2026-10-10] Back 一律保存并直接退出设置, 不再先回到首项再退(无论当前选中第几项都直接退出)。
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    SETTINGS.saveToFile();
    onGoHome();
    return;
  }

  const auto& metrics = UITheme::getInstance().getMetrics();
  int tx = 0;
  int ty = 0;
  // 列表区从 header 下方直接开始(无 tabBar)
  const int listTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int listHeight =
      renderer.getScreenHeight() - (metrics.topPadding + metrics.headerHeight + metrics.buttonHintsHeight +
                                    metrics.verticalSpacing * 2);

  // [2026-10-14 修正·第二版] 列表按常规顺序绘制(见 drawSettingsList 的 item 0→N), 触摸行→索引映射无需镜像:
  //   逻辑顶行(y 最小)对应 0 号, row 直接 + pageStart 即可对上绘制空间。设备物理 180° 翻转与软件
  //   PortraitInverted 的 180° 旋转相互抵消, tapToLogical 已把触摸归一到正确方向的逻辑坐标, 故映射与未
  //   翻转时完全一致。
  // 触摸命中:把屏幕 y 坐标映射到当前可见页内的设置项索引(0-based)
  auto settingIndexFromPoint = [&](const int x, const int y, int& settingIndex) {
    (void)x;
    if (settingsCount <= 0 || y < listTop || y >= listTop + listHeight) return false;
    const int rowStep = kSettingsRowHeight;
    if (rowStep <= 0) return false;
    const int pageItems = (listHeight > 0) ? std::max(1, listHeight / kSettingsRowHeight) : 1;
    const int selectedRow = std::max(0, selectedSettingIndex);
    const int pageStart = listPageStart(selectedSettingIndex, pageItems);
    const int row = (y - listTop) / rowStep;  // 0..pageItems-1, 逻辑从上到下
    if (row < 0 || row >= pageItems) return false;
    const int touched = pageStart + row;  // 常规顺序: 顶行=0 号, 与绘制端同序
    if (touched < 0 || touched >= settingsCount) return false;
    settingIndex = touched;
    return true;
  };

  // [2026-11-14 滑动误触发点击修复] 不再用 wasScreenTouchDown(按下候选)直接提交
  //   selectedSettingIndex: 原实现在滑动的头 90ms(位移还没超过 tap slop)就把选中项改成
  //   手指所在行, 并 return 吞掉本帧后续处理; 手势变成滑动后选中项也不会回滚, 表现为
  //   "往下滑时手指停留的地方菜单被选中"。选中/切换统一交给下方 wasScreenTapped
  //   (真·tap, 已被 InputManager 的拖动/超长按否决), 导航交给 wasSwipe。
  //   代价仅是没有"按下瞬间的高亮" —— e-ink 刷新 ~400ms, 该反馈本来也不可见。
  if (mappedInput.wasScreenTapped(tx, ty)) {
    int tappedSetting = -1;
    if (settingIndexFromPoint(tx, ty, tappedSetting)) {
      selectedSettingIndex = tappedSetting;
      toggleCurrentSetting();
      requestUpdate();
      return;
    }
  }

  // 导航:单条列表内移动;drawList 按可见行数自动翻页(带滚动条)
  const auto& navMetrics = UITheme::getInstance().getMetrics();
  const int settingsListHeight =
      renderer.getScreenHeight() - (navMetrics.topPadding + navMetrics.headerHeight + navMetrics.buttonHintsHeight +
                                    navMetrics.verticalSpacing * 2);
  const int settingsPageItems = (settingsListHeight > 0) ? std::max(1, settingsListHeight / kSettingsRowHeight) : 1;
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    // 作用: turnListPage() —— 只翻视口, selectedIndex 保持不变(滑动后原选中项不动)。
    turnListPage(selectedSettingIndex, settingsCount, settingsPageItems, true);
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    // 作用: turnListPage() —— 只翻视口, selectedIndex 保持不变(滑动后原选中项不动)。
    turnListPage(selectedSettingIndex, settingsCount, settingsPageItems, false);
    requestUpdate();
    return;
  }

  buttonNavigator.onNextRelease([this] {
    selectedSettingIndex = ButtonNavigator::nextIndex(selectedSettingIndex, settingsCount);
    requestUpdate();
  });

  buttonNavigator.onPreviousRelease([this] {
    selectedSettingIndex = ButtonNavigator::previousIndex(selectedSettingIndex, settingsCount);
    requestUpdate();
  });
}

void SettingsActivity::toggleCurrentSetting() {
  int selectedSetting = selectedSettingIndex;  // [2026-08-04] 扁平列表后 selectedSettingIndex 为 0-based
  if (selectedSetting < 0 || selectedSetting >= settingsCount) {
    return;
  }

  const auto& setting = (*currentSettings)[selectedSetting];

  if (setting.nameId == StrId::STR_POWER_OFF_TIMER) {
    cyclePowerOffTimeout();
    return;
  }

  if (setting.type == SettingType::TOGGLE && setting.valuePtr != nullptr) {
    // Toggle the boolean value using the member pointer
    const bool currentValue = SETTINGS.*(setting.valuePtr);
    SETTINGS.*(setting.valuePtr) = !currentValue;
  } else if (setting.type == SettingType::ENUM && setting.valuePtr != nullptr) {
    const uint8_t currentValue = SETTINGS.*(setting.valuePtr);
    if (setting.enumValues.size() > 2) {
      const auto valuePtr = setting.valuePtr;
      optionPopup.show(setting.nameId, setting.enumValues.data(), static_cast<int>(setting.enumValues.size()),
                       currentValue, [this, valuePtr](int idx) {
                         SETTINGS.*valuePtr = idx;
                         SETTINGS.saveToFile();
                         rebuildSettingsLists();
                       });
      requestUpdate();
      return;
    }
    SETTINGS.*(setting.valuePtr) = (currentValue + 1) % static_cast<uint8_t>(setting.enumValues.size());
  } else if (setting.type == SettingType::ENUM && setting.valueGetter && setting.valueSetter) {
    // 动态枚举(如 Power-off Screen / 对齐方式):经 NVS 持久化的选项,无对应 SETTINGS 成员指针,
    // 借 getter/setter 读写;>3 项弹选项框选择,<=3 项在 Confirm 上循环切换(如 对齐方式 截断+对齐→右对齐→左对齐→截断+对齐)。
    const uint8_t totalValues = setting.enumStringValues.empty()
                                    ? static_cast<uint8_t>(setting.enumValues.size())
                                    : static_cast<uint8_t>(setting.enumStringValues.size());
    const uint8_t cur = setting.valueGetter();
    if (totalValues > 3) {
      const auto valueSetter = setting.valueSetter;
      auto onSelect = [this, valueSetter](int idx) {
        valueSetter(idx);
        SETTINGS.saveToFile();
        rebuildSettingsLists();
      };
      if (!setting.enumStringValues.empty()) {
        optionPopup.show(setting.nameId, setting.enumStringValues, cur, std::move(onSelect));
      } else {
        optionPopup.show(setting.nameId, setting.enumValues.data(), static_cast<int>(setting.enumValues.size()), cur,
                         std::move(onSelect));
      }
      requestUpdate();
      return;
    }
    setting.valueSetter((cur + 1) % totalValues);
  } else if (setting.type == SettingType::VALUE && setting.valuePtr != nullptr) {
    const int8_t currentValue = SETTINGS.*(setting.valuePtr);
    if (currentValue + setting.valueRange.step > setting.valueRange.max) {
      SETTINGS.*(setting.valuePtr) = setting.valueRange.min;
    } else {
      SETTINGS.*(setting.valuePtr) = currentValue + setting.valueRange.step;
    }
  } else if (setting.type == SettingType::ACTION) {
    auto resultHandler = [this](const ActivityResult&) { SETTINGS.saveToFile(); };

    switch (setting.action) {
      case SettingAction::Language:
        // [2026-09-10] 语言入口: 跳 LanguageSelectActivity, 仅显示 EN/ZH/JP 三项,
        //   选择后由该 Activity 自己写 SETTINGS.language + saveToFile() + 立即刷 UI。
        //   这里只需 startActivityForResult, 结果回到设置列表时 I18n 已切好, 列表标题"Settings"
        //   等文案会自动显示新语种(由 tr(STR_LANGUAGE) 走新的 Language::* 查表)。
        startActivityForResult(std::make_unique<LanguageSelectActivity>(renderer, mappedInput), resultHandler);
        break;
      case SettingAction::RemapFrontButtons:
        startActivityForResult(std::make_unique<ButtonRemapActivity>(renderer, mappedInput), resultHandler);
        break;
      case SettingAction::ClearCache: {
        // [2026-09-04] 确认弹框改为 OptionPopup(与 Transfer Methods / Power-off Screen 同款):
        //   标题用 STR_CLEAR_READING_CACHE, 选项 [Cancel, Confirm]; 默认高亮 Cancel(idx=0),
        //   避免误触 Confirm 直接清除。选中 Confirm(idx=1)才启动 ClearCacheActivity 执行实际清除
        //   [2026-10-26 改: 保留图书索引(epub_*等缓存目录)/最近阅读(recent.json)/翻页记录(state.json,
        //   recent.json 进度%), 其余缓存 + NVS 固定 key 照清], 并展示进度/结果页。
        static const StrId kClearCacheOptions[] = {StrId::STR_CANCEL, StrId::STR_CONFIRM};
        optionPopup.show(
            StrId::STR_CLEAR_READING_CACHE, kClearCacheOptions,
            static_cast<int>(sizeof(kClearCacheOptions) / sizeof(kClearCacheOptions[0])),
            /*currentIndex=*/0,
            [this](int idx) {
              if (idx == 1) {  // Confirm —— 启动 ClearCacheActivity 执行清除
                startActivityForResult(std::make_unique<ClearCacheActivity>(renderer, mappedInput),
                                       [this](const ActivityResult&) {
                                         // [2026-09-08 用户要求] 清除完成回到设置页: 重新加载数据并刷新界面。
                                         //   ⚠️ 这里【不能】用 saveToFile(): NVS 的固定 key 刚被 NvsStore::clearAll()
                                         //   逐键清掉, 写回会把清除前的旧设置(壁纸路径/关机画面/开机密码相关状态)存回 NVS,
                                         //   清除等于白做。正确语义是 loadFromFile() 从已清空的存储回读。
                                         SETTINGS.loadFromFile();      // 设置: 从已清空的 NVS 回读(回到默认值)
                                         RECENT_BOOKS.loadFromFile();  // 最近阅读: [2026-10-26] recent.json 已保留, 回读后列表/进度原样
                                         rebuildSettingsLists();       // 设置列表按回读后的值重建(条目当前值同步)
                                         requestUpdate();              // 触发设置页重绘(pop 完成后生效)
                                       });
              }
              // idx == 0 (Cancel) → OptionPopup 已自动关闭, 留在设置页, 不清除。
            });
        requestUpdate();
        return;
      }
      case SettingAction::FactoryReset: {
        // [2026-10-26] 恢复出厂设置 —— 与 ClearCache 同款 OptionPopup 二次确认(默认高亮 Cancel
        //   防误触): 选中 Confirm(idx=1)才启动 FactoryResetActivity 执行实际删除(全量清
        //   /.aireader/ 索引/最近阅读/进度/书签/配置 + NVS 全清含 rc_*/rt_* + 设置回默认 +
        //   Wi-Fi 凭据清空), 完成后 esp_restart() 自动重启, 无返回路径(不需要 resultHandler)。
        //   用户书籍(/Cloud/Book/ 等)与字体(/fonts、/.fonts)保留(2026-10-26 代码核实)。
        static const StrId kFactoryResetOptions[] = {StrId::STR_CANCEL, StrId::STR_CONFIRM};
        optionPopup.show(
            StrId::STR_FACTORY_RESET, kFactoryResetOptions,
            static_cast<int>(sizeof(kFactoryResetOptions) / sizeof(kFactoryResetOptions[0])),
            /*currentIndex=*/0,
            [this](int idx) {
              if (idx == 1) {  // Confirm —— 启动 FactoryResetActivity(内部删除完成后自动重启)
                // [2026-11-16 SD 守卫] 恢复出厂的删除主体在 SD 卡(/.aireader)上, 而
                //   clearAllReaderCache 对"/.aireader 打不开"是静默 return(0,0) —— SD 没挂上
                //   (静默重启回设置页后卡未就绪/拔卡/开机挂载失败)时 NVS 侧照清, 表现为"看似
                //   恢复成功, 阅读记录原封不动"。与 SyncSystemUpdate/FontUpdate(:645/:661)
                //   同口径: Confirm 后先过 requireSdCard() 三段式(Activity.cpp:117 —— 已挂载
                //   零开销放行 / 未挂 Storage.begin() 按需补挂一次 / 仍无卡弹 "Please insert
                //   SD card" 停留本页), 补挂失败就不进执行页。补挂成功触发的
                //   reloadSdBackedStores() 在此无副作用: 随后执行页全删 + esp_restart。
                if (!requireSdCard()) return;
                startActivityForResult(std::make_unique<FactoryResetActivity>(renderer, mappedInput),
                                       [this](const ActivityResult&) {
                                         // 正常不会走到这里(执行页以 esp_restart() 结束, 不返回);
                                         // 兜底: 仍按"数据已清"语义从存储回读 + 重建列表。
                                         SETTINGS.loadFromFile();
                                         RECENT_BOOKS.loadFromFile();
                                         rebuildSettingsLists();
                                         requestUpdate();
                                       });
              }
              // idx == 0 (Cancel) → OptionPopup 已自动关闭, 留在设置页, 不执行。
            });
        requestUpdate();
        return;
      }
      case SettingAction::BootPassword:
        // [2026-09-05 用户要求] 已设置开机密码 → 弹 OptionPopup 让用户选"重置/关闭";
        //   未设置 → 直接开数字弹框设置新密码(保持原有逻辑)。两路都不跳独立 Activity,
        //   弹框浮在 paintUnderlyingContent() 重画的设置列表之上(与 Power off Screen 同路径)。
        if (NvsStore::instance().hasBootPassword()) {
          // 已设: 选项 = 取消(默认) / 重置开机密码 / 关闭开机密码
          static const StrId kBootPwOptions[] = {
              StrId::STR_CANCEL,                 // 0: 取消(默认不选, 弹框自动关闭留设置页)
              StrId::STR_RESET_BOOT_PASSWORD,    // 1: 重置 → 重新设置新密码
              StrId::STR_DISABLE_BOOT_PASSWORD,  // 2: 关闭 → 清除 NVS 密码
          };
          optionPopup.show(
              StrId::STR_BOOT_PASSWORD, kBootPwOptions,
              static_cast<int>(sizeof(kBootPwOptions) / sizeof(kBootPwOptions[0])),
              /*currentIndex=*/0,
              [this](int idx) {
                switch (idx) {
                  case 1:  // 重置: 复用既有数字弹框重新设置(输完由 onBootPasswordEntered 存 NVS 覆盖)
                    openBootPasswordPad();
                    break;
                  case 2:  // 关闭: 清除 NVS 开机密码(值列随即变 Disabled, 留在设置页)
                    NvsStore::instance().clearBootPassword();
                    LOG_INF("SET", "Boot password disabled by user (NVS cleared)");
                    break;
                  default:  // 0 = Cancel: OptionPopup 已自动关闭, 留在设置页
                    break;
                }
                requestUpdate();
              });
        } else {
          // 未设: 直接开数字弹框设置新密码(原有行为)
          openBootPasswordPad();
        }
        requestUpdate();
        return;
      case SettingAction::Wifi: {
        // [2026-11-11 用户指令] Wi-Fi 连接界面改为"打开即静默重启"(与传书 3/4/5、扫码 14/15、
        //   更新 16/17 七个入口完全同构): 打开"启动中"跳板页(标题=Wi-Fi, 屏中"正在启动中..."),
        //   用户按下后 ~0.5s 即有界面反馈; 首帧上屏后由 EmptyActivity::onEnter 统一
        //   clearNavigationRecord + silentRestart(true) —— 屏幕保持跳板页画面直至重启完成,
        //   重启后按 reopenType==18 直进 WifiSelectionActivity(全新堆, Wi-Fi 扫描/连接不与
        //   上一界面的残留状态/碎片争内存)。
        //   autoConnect=false 语义(2026-08-22 用户要求)由重启路由分支保持: 进入后不自动连
        //   历史 ssid, 完全由用户在列表内点选。
        NvsStore::instance().setReopenFile(18, "");  // type=18 = 重启后重进 Wi-Fi 连接界面
        activityManager.replaceActivity(std::make_unique<EmptyActivity>(
            renderer, mappedInput, /*titleId=*/StrId::STR_WIFI));
        return;
      }
      // case SettingAction::VoiceToText: {
      //   // [2026-11-19 隐藏] 语音转文字入口已移除(见 SettingsList.h 注释); 恢复时连同
      //   //   顶部 include "activities/util/VoiceRecorderActivity.h" 一并取消注释。
      //   startActivityForResult(std::make_unique<VoiceRecorderActivity>(renderer, mappedInput),
      //                          resultHandler);
      //   break;
      // }

      // --- [2026-09-04] 由首页迁入的 Scan QR + Sync/App 二级页的 8 项 ---
      //   [2026-11-10 更新] ScanQr/ScanQrReconfig 两入口改为"打开即静默重启"(与传书三分支同构,
      //   见各 case 注释); 其余 Sync/App 子项仍走 startActivityForResult(返回栈保留本设置页)。
      case SettingAction::ScanQr: {
        // [2026-11-10 用户指令] 扫码绑定改为"打开即静默重启", 与传书三分支(手机/电脑/热点)完全同构:
        //   NimBLE+Wi-Fi 建栈是重内存事件, 入口重启给传输/扫码页一个全新堆, 不背长会话碎片
        //   (旧 startActivityForResult 直进无此效果)。重启后由 main.cpp 按 reopenType==14
        //   直进 VRCodeActivity(绑定模式), 并把设置页(定位到本项 ScanQr)垫在栈底 ——
        //   FLASH_SOFT_DU 下 VRCode 退出为就地回收, finish() 弹栈回设置并选中本项。
        //   [导航记录 2026-09-22 解耦] returnNavPath/returnListIndex 由 main.cpp 重启路由按
        //   本项索引传入, 此处不再经 startActivityForResult 传参。
        NvsStore::instance().setReopenFile(14, "");  // type=14 = 重启后重进扫码绑定(ScanQr 行, 索引 1)
        vrcodeBleRestartBudgetReset();               // 作用: 清历史 BLE 建栈失败预算, 保证本次重开必定尝试进入
        // [2026-11-10 用户指令] 不再原地 toast+重启: 打开"启动中"跳板页(设置同款标题栏, 标题=
        //   扫码绑定设备, 屏中"正在启动中"), 用户按下后 ~0.5s 即有界面反馈; 首帧上屏后由
        //   EmptyActivity::onEnter 统一 clearNavigationRecord + silentRestart(true) —— 屏幕保持
        //   跳板页画面直至重启完成, 重启后按 reopenType==14 进 VRCodeActivity。
        activityManager.replaceActivity(std::make_unique<EmptyActivity>(
            renderer, mappedInput, /*titleId=*/StrId::STR_HOME_SCAN_QR));
        return;
      }
      case SettingAction::ScanQrReconfig: {
        // [2026-11-10 用户指令] 扫码重新配网与 ScanQr 完全同构: 打开即静默重启, 区别仅在
        //   reopenType==15(重启路由据此传 appendWifiReset=true + 重新配网标题/步骤文案)。
        NvsStore::instance().setReopenFile(15, "");  // type=15 = 重启后重进扫码重新配网(ScanQrReconfig 行, 索引 2)
        vrcodeBleRestartBudgetReset();               // 作用: 同 ScanQr
        // [2026-11-10] 同 ScanQr: 打开"启动中"跳板页(标题=扫码重新配网), 重启移交 EmptyActivity。
        activityManager.replaceActivity(std::make_unique<EmptyActivity>(
            renderer, mappedInput, /*titleId=*/StrId::STR_HOME_SCAN_QR_RECONFIG));
        return;
      }
      case SettingAction::SyncSavedNetworks:
        startActivityForResult(std::make_unique<SavedNetworksActivity>(renderer, mappedInput), resultHandler);
        break;
      case SettingAction::TransferMethods: {
        // 聚合子菜单: 弹 OptionPopup(保留背景, 不整屏白), 列出各传书方式; 选中则跳转对应 Activity。
        //   顺序(用户 2026-10 要求: U 盘传书放在手机传书之上):
        //     0) USB Disk Transfer  —— 独占式 U 盘模式(freeink::UsbMassStorage), 仅 FREEINK_CAP_USB_MSC 板型出现
        //     1) Phone Transfer   —— STA 模式, 复用 PhoneTransferActivity(自管 Wi-Fi)
        //     2) Computer Transfer —— STA 模式, CrossPointWebServerActivity + autoConnectWifi + computerTransferEntry
        //     3) Other Transfer  —— 热点传书, CrossPointWebServerActivity + startAsHotspot (跳过模式选择, 直起热点)
        //   OptionPopup 默认 dimBackdrop=false, 弹框下保留设置页背景(由 paintUnderlyingContent 修复)。
        //   用 static vector 承载选项(回调异步在 handleInput 里触发, 需保证指针持续有效);
        //   回调按"选中项的 StrId 值"而非下标分发, 使 U 盘项可选前置而不扰动其余分支。
        static std::vector<StrId> kTransferMethodsOptions;
        kTransferMethodsOptions.clear();
#if FREEINK_CAP_USB_MSC
        kTransferMethodsOptions.push_back(StrId::STR_SYNC_USB_TRANSFER);  // 独占式 U 盘传书(置于手机传书之上)
#endif
        kTransferMethodsOptions.push_back(StrId::STR_SYNC_PHONE_TRANSFER);
        kTransferMethodsOptions.push_back(StrId::STR_SYNC_COMPUTER_TRANSFER);
        kTransferMethodsOptions.push_back(StrId::STR_SYNC_OTHER_METHODS);
        // StrId::STR_SYNC_SD_BLUETOOTH 暂未启用。
        optionPopup.show(
            StrId::STR_TRANSFER_METHODS, kTransferMethodsOptions.data(),
            static_cast<int>(kTransferMethodsOptions.size()),
            /*currentIndex=*/0,
            [this, kTransferMethodsOptions](int idx) {
              auto resultHandler = [this](const ActivityResult&) { SETTINGS.saveToFile(); };
              const StrId sel = (idx >= 0 && idx < static_cast<int>(kTransferMethodsOptions.size()))
                                   ? kTransferMethodsOptions[idx]
                                   : StrId::STR_SYNC_OTHER_METHODS;
              if (sel == StrId::STR_SYNC_USB_TRANSFER) {
                // [独占式 U 盘] 把 SD 卡以 USB-MSC 暴露给主机; UsbDiskTransferActivity 内部负责
                //   suspendForUsb() + UsbMassStorage::begin() 与退出时的 end() + resumeFromUsb()。
                startActivityForResult(std::make_unique<UsbDiskTransferActivity>(renderer, mappedInput),
                                      resultHandler);
              } else if (sel == StrId::STR_SYNC_PHONE_TRANSFER) {
                // [2026-10-29 静默重启重置内存] 点击"手机传书"即静默重启(新堆起 Wi-Fi/BLE, 不背长会话碎片),
                //   重启后由 main.cpp 路由按 reopenType==3 直进 PhoneTransferActivity(与设置→传书入口同构)。
                //   [2026-11-10 晚恢复] 深夜的"黑基常开免重启直进"实验撤销(用户指令: 所有传输模式都静默重启
                //   去打开): 传输页 Wi-Fi 建栈是全固件最重的内存事件(实测 largest 87.9→30.9KB 卡死), 免重启
                //   直进会让长会话碎片化累积到传输页; 入口重启给传输页一个全新堆, 退出改为就地回收
                //   (WIFI_OFF 整套拆驱动, 见 WebServer/PhoneTransfer onExit), 不再有"重启恢复差分基准"依赖。
                NvsStore::instance().setReopenFile(3, "");  // type=3 = 重启后重进 PhoneTransfer
                transferRestartBudgetReset();               // 清掉历史低堆重启预算, 保证本次重开必定尝试进入(不被 stale 计数挡住)
                // [2026-11-10 修复] 清空 RTC 导航记录: 此刻 navPath=="settings"(设置页 onExit/onEnter 所写),
                //   不清的话 setup() 路由先命中 navPath==kNavSettings 分支回设置列表, reopenType==3 被抢跑
                //   (实测: 点"手机传书"黑刷重启后回到设置页而非传书页)。
                clearNavigationRecord();
                // [2026-11-10 用户指令] 同扫码入口: 打开"启动中"跳板页(设置同款标题栏, 标题=
                //   手机传书, 屏中"正在启动中"), 首帧上屏后由 EmptyActivity::onEnter 统一
                //   clearNavigationRecord + silentRestart(true), 重启后按 reopenType==3
                //   直进 PhoneTransferActivity。按下即有界面反馈, 不再原地等待。
                activityManager.replaceActivity(std::make_unique<EmptyActivity>(
                    renderer, mappedInput, /*titleId=*/StrId::STR_SYNC_PHONE_TRANSFER));
              } else if (sel == StrId::STR_SYNC_COMPUTER_TRANSFER) {
                // [2026-10-29 静默重启重置内存] 点击"电脑传书"即静默重启, 重启后按 reopenType==4
                //   直进 CrossPointWebServerActivity(autoConnectWifi + computerTransferEntry), 与设置→传书入口同构。
                //   [2026-11-10 晚恢复] 同手机传书分支: 免重启直进撤销, 恢复入口静默重启 + 退出就地回收。
                NvsStore::instance().setReopenFile(4, "");  // type=4 = 重启后重进 Computer Transfer
                transferRestartBudgetReset();
                // [2026-11-10 修复] 同手机传书分支: 清 navPath 防 kNavSettings 分支抢跑 reopenType==4。
                clearNavigationRecord();
                // [2026-11-10] 同手机传书分支: 跳板页(标题=电脑传书), 重启移交 EmptyActivity,
                //   重启后按 reopenType==4 直进 CrossPointWebServerActivity。
                activityManager.replaceActivity(std::make_unique<EmptyActivity>(
                    renderer, mappedInput, /*titleId=*/StrId::STR_SYNC_COMPUTER_TRANSFER));
              } else {  // STR_SYNC_OTHER_METHODS —— 热点传书, 设备发起 Wi-Fi 热点
                // [2026-10-29 静默重启重置内存] 点击"热点传书"即静默重启(主要目的=重置内存),
                //   重启后按 reopenType==5 直起 CrossPointWebServerActivity(startAsHotspot=true),
                //   与设置→传书→热点传书点击入口完全同构(不再落回 OtherTransferActivity 指南页)。
                //   [2026-11-10 晚恢复] 同手机传书分支: 免重启直进撤销, 恢复入口静默重启 + 退出就地回收。
                NvsStore::instance().setReopenFile(5, "");  // type=5 = 重启后直起热点
                transferRestartBudgetReset();
                // [2026-11-10 修复] 同手机传书分支: 清 navPath 防 kNavSettings 分支抢跑 reopenType==5。
                clearNavigationRecord();
                // [2026-11-10] 同手机传书分支: 跳板页(标题=热点传输), 重启移交 EmptyActivity,
                //   重启后按 reopenType==5 直起 CrossPointWebServerActivity(startAsHotspot)。
                activityManager.replaceActivity(std::make_unique<EmptyActivity>(
                    renderer, mappedInput, /*titleId=*/StrId::STR_HOTSPOT_TRANSFER));
              }
            });
        requestUpdate();
        return;
      }
      case SettingAction::SyncAppGuide:
        // 与 SyncAppActivity.cpp:136-144 一致: 标题与两步文案为字面量英文(沿用本工程"短静态英文
        //   不强制 i18n"惯例); qrPayload 用设备序列号, 手机 App 扫码即可识别本机并绑定/配网。
        //   构造签名: AppGuideActivity(GfxRenderer&, MappedInputManager&, headerTitle, stepOne, stepTwo, qrPayload)。
        // [2026-09-08] 提示 1 文案改为聚焦"扫码下载 AI-Reader App"; 之前一长串含绑定/蓝牙等解释被砍掉, 更直白。
        startActivityForResult(
            std::make_unique<AppGuideActivity>(
                renderer, mappedInput,
                /*headerTitle=*/tr(STR_APP_GUIDE),
                /*stepOne=*/tr(STR_SCAN_QR_DOWNLOAD_APP),
                /*stepTwo=*/tr(STR_TAP_PLUS_QR_BIND),
                /*qrPayload=*/"https://ai-reader.com.cn/download/#/"),
            resultHandler);
        break;
      case SettingAction::SyncSystemUpdate: {
        // [2026-11-12 SD 守卫] 系统更新包下载/校验落 SD 的 /Cloud 目录, 无卡必然做不成 ——
        //   与 Home 各 SD 入口同口径: 入口先过 requireSdCard()(Activity.cpp:97 三段式:
        //   已挂载零开销放行 / 未挂按需补挂 / 仍无卡弹 "Please insert SD card" 1.2s +
        //   requestUpdate 恢复设置列表), 不再进入下方静默重启流程(原流程无卡时白吃
        //   重启→boot→ensureSdReadyForReopen 失败→静默回 Home 全程无提示)。
        if (!requireSdCard()) return;
        // [2026-11-10 用户指令] 系统更新改"打开即静默重启"(与传书三分支/扫码两分支同构):
        //   重启后由 main.cpp 按 reopenType==16 直进 SystemUpdateActivity, 并把设置页(定位到本项)
        //   垫在栈底 —— 本页退出(onExit 记录 kNavSettings+18 静默重启)回设置列表并选中本项。
        //   [导航记录 2026-09-22 解耦] 此处清 navPath 防 kNavSettings 分支抢跑 reopenType==16。
        NvsStore::instance().setReopenFile(16, "");  // type=16 = 重启后重进系统更新(SyncSystemUpdate 行, 索引 19 —— [2026-11-25] MyFonts 插入后 +1)
        // [2026-11-10 用户指令] 同扫码/传书入口: 打开"启动中"跳板页(标题=System Update),
        //   首帧上屏后由 EmptyActivity::onEnter 统一清导航记录 + 静默重启, 重启后按
        //   reopenType==16 进 SystemUpdateActivity(设置页垫栈底定位本项)。
        activityManager.replaceActivity(std::make_unique<EmptyActivity>(
            renderer, mappedInput, /*titleId=*/StrId::STR_SYNC_SYSTEM_UPDATE));
        return;
      }
      case SettingAction::MyFonts: {
        // [2026-11-23] 我的字体: 展示激活历史(名字+路径)并一键切换。页面功能依赖 SD
        //   (登记路径 exists 探测 / ensureLoaded 加载字体), 入口先过 requireSdCard()
        //   (与字体更新同口径: 无卡弹提示停留本页)。
        if (!requireSdCard()) return;
        // startActivityForResult: 返回时回设置页(与 AppGuide 等动作项返回栈行为一致)。
        startActivityForResult(std::make_unique<MyFontsActivity>(renderer, mappedInput), resultHandler);
        break;
      }
      case SettingAction::FontUpdate: {
        // [2026-11-12 SD 守卫] 字体包下载/缓存清理由 SD 承载(同 SystemUpdate): 无卡时
        //   requireSdCard() 弹提示停留本页, 不进静默重启(同上方 SyncSystemUpdate 口径)。
        if (!requireSdCard()) return;
        // [2026-11-10 用户指令] 字体更新与系统更新完全同构: reopenType==17 → FontUpdateActivity(索引 17)。
        NvsStore::instance().setReopenFile(17, "");  // type=17 = 重启后重进字体更新(FontUpdate 行, 索引 18 —— [2026-11-25] MyFonts 插入后 +1)
        activityManager.replaceActivity(std::make_unique<EmptyActivity>(
            renderer, mappedInput, /*titleId=*/StrId::STR_FONT_UPDATE));
        return;
      }

      case SettingAction::None:
        // Do nothing
        break;
    }
    return;  // Results will be handled in the result handler, so we can return early here
  } else {
    return;
  }

  // [2026-10-13 全局方向实时应用] Rotation 改动后立即生效, 无需重启:
  //   此前方向只在 main.cpp 开机时应用一次, 设置页改值只写 SETTINGS.orientation → 界面不反转。
  //   仅在 renderer 实际方向与目标不一致时才 set + forceFullClearNext(避免改任意设置都触发 GC 黑闪)。
  {
    const GfxRenderer::Orientation desired =
        (SETTINGS.orientation == CrossPointSettings::ORIENTATION::INVERTED)
            ? GfxRenderer::Orientation::PortraitInverted
            : GfxRenderer::Orientation::Portrait;  // 设置项仅暴露 竖屏 / 反转(竖屏180) 两档
    if (renderer.getOrientation() != desired) {
      // [2026-10-13 诊断] 串口确认"设置页改 Rotation 立即应用"真的执行了:
      //   renderer 旧值 -> 新值; 若串口看不到本行, 说明这段代码在设备上跑的固件里不存在(旧固件)。
      LOG_INF("SET", "Rotation live-apply: renderer %d -> %d (SETTINGS.orientation=%u)",
              static_cast<int>(renderer.getOrientation()), static_cast<int>(desired),
              SETTINGS.orientation);
      renderer.setOrientation(desired);
      renderer.forceFullClearNext();  // 旧方向的帧内容必须全清, 否则新方向首帧残留旧画面
    }
  }

  SETTINGS.saveToFile();
  rebuildSettingsLists();
  if (settingsCount > 0) selectedSettingIndex = std::min(selectedSettingIndex, settingsCount - 1);
}

// [2026-09-18] 关机定时改为三态循环选择(取代原 IntervalSelectionActivity 数值弹框):
//   可选值固定为 {5分钟, 15分钟, 从不(Never)}; 每次 Confirm 按下(或触摸点击该项)前进一档并循环。
//   存储仍走 powerOffTimeoutMinutes 原字段(0 = POWER_OFF_TIMEOUT_DISABLED = Never),
//   JSON key 不变、main.cpp 定时器逻辑对 0 的处理不变、settingValueText() 已负责
//   0→"从不" / 其余→"%u 分钟" 的渲染, 故显示与持久化均无需改动。
void SettingsActivity::cyclePowerOffTimeout() {
  // 三态值表: 索引 0=5分钟, 1=15分钟, 2=从不(Never, 即 POWER_OFF_TIMEOUT_DISABLED=0)。
  // 用 constexpr 本地数组, 编译期常量、不进 .bss/.data/.noinit, 不占用静态 DRAM(守 DRAM-total 铁律)。
  constexpr uint8_t kCycle[] = {5, 15, CrossPointSettings::POWER_OFF_TIMEOUT_DISABLED};
  constexpr size_t kCycleSize = sizeof(kCycle) / sizeof(kCycle[0]);

  const uint8_t cur = SETTINGS.powerOffTimeoutMinutes;
  // 定位当前值在三态表中的位置; 未命中(如旧存档非 5/15/Never 的值)默认落在末档之前 → 首次按下回到第 0 档(5分钟)。
  size_t idx = kCycleSize - 1;
  for (size_t i = 0; i < kCycleSize; ++i) {
    if (cur == kCycle[i]) { idx = i; break; }
  }
  const uint8_t next = kCycle[(idx + 1) % kCycleSize];
  SETTINGS.powerOffTimeoutMinutes = next;
  LOG_DBG("PWR", "powerOffTimeout cycle: %u -> %u", cur, next);
  SETTINGS.saveToFile();
  requestUpdate();
}

// [2026-09-05] 开机密码: 设置页内部数字弹框(两列 1~5 / 6~9,0, Left/Right 选择, 默认选中 1)。
//   位数 = NumberPadPopup::kDefaultDigitCount(与开机锁屏 BootLockActivity 共用同一常量,
//   保证"设置几位"与"解锁输几位"永远一致)。无输入时 Back 取消, 弹框自动关闭留在设置页。
void SettingsActivity::openBootPasswordPad() {
  bootPwdPad_.show(StrId::STR_BOOT_PASSWORD, NumberPadPopup::kDefaultDigitCount,
                   [this](const std::string& code) { onBootPasswordEntered(code); },
                   [this] { requestUpdate(); });  // 取消: 弹框已自行关闭, 请求重绘回设置列表
}

// 【作用】数字码输入完成: 写入 NVS 并弹结果提示(复用设置页既有 optionPopup,
//   同样浮在设置列表上), OK 关闭后留在设置页; 值列(Set/Disabled)由 settingValueText()
//   每帧动态查询 NvsStore, 无需 rebuildSettingsLists()。
// 【入参】code —— 逐位确认得到的数字码串(如 "35", 长度 = kDefaultDigitCount)。
// 【返回值】无。
void SettingsActivity::onBootPasswordEntered(const std::string& code) {
  // 作用: NvsStore::setBootPassword(code) —— 把数字码串写入 NVS bootpw 键(覆盖式)。
  NvsStore::instance().setBootPassword(code);
  LOG_INF("SET", "Boot password set (%u digits, NVS)", static_cast<unsigned>(code.size()));
  const StrId ok = StrId::STR_OK_BUTTON;
  optionPopup.show(StrId::STR_BOOT_PASSWORD, &ok, 1, 0, [this](int) { /* OK: 仅关闭弹框 */ });
  requestUpdate();
}

// [2026-09-04] 抽出底层绘制体(header + 设置列表 + 按钮提示), 不含 displayBuffer,
//   供 render() 在 OptionPopup 弹出时作为背景重绘使用。
//   这样从 PhoneTransfer / CrossPointWebServer / 其他子 Activity 返回后,
//   即使 framebuffer 已被子 Activity 写成白色, 也能在弹 popup 之前先画回设置页内容。
void SettingsActivity::paintUnderlyingContent() {
  renderer.clearScreen();

  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const auto& metrics = UITheme::getInstance().getMetrics();

  // [2026-12-01 字形预取·按页生命周期] 真机取证(SET render prof): 本页 sdMiss=49~58/帧 ——
  //   中文条目名 flash 字体无中文字形 → 全走 SD 回退字库(14pt UI 实例, 8/10/12pt 小号统一钳到
  //   14pt, header/hints 与列表共用), mini 区 8 槽 ring 装不下 ~50 个常用字 → 每帧逐字 SD 读
  //   (SdFat 扇区缓存热才只烧 ~25ms)。RBPP 同款语义: 只背当前屏、翻页重背、退出释放 ——
  //   页首变化(进页首帧/翻页)时对本页可见行 + header 标题 + 底部按键提示 整批 prewarm(SdCardFont
  //   内部顺序 SD 读, 比逐字随机读高效), 替换上一批; 堆闸门 largest>=40KB, 不过闸跳过(维持现状
  //   只慢不崩)。放在绘制前: 本帧画字即命中新 mini。退出(onExit)走 releaseSdCardFontCaches(true)
  //   整批归还。触发条件 = 页首变化【或】mini 位图区被外部释放(阅读器退出/空闲卸载清 mini, 而从
  //   子页弹栈返回本页不重跑 onEnter —— 此时必须重新预取, 否则整屏逐字 SD 读)。
  {
    const int listRectHeight = pageHeight - (metrics.topPadding + metrics.headerHeight +
                                             metrics.buttonHintsHeight + metrics.verticalSpacing * 2);
    const int pageItems =
        (kSettingsRowHeight > 0) ? std::max(1, listRectHeight / kSettingsRowHeight) : 1;
    const int pageStartIndex = listPageStart(selectedSettingIndex, pageItems);
    if (pageStartIndex != prewarmedPageStart_ || !renderer.sdFontRenderCachePresent()) {
      prewarmedPageStart_ = pageStartIndex;
      if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= 40u * 1024u && currentSettings != nullptr &&
          settingsCount > 0) {
        // header 标题 + 可见行条目名/值列 + 底部四键提示, 一次背上(同一 14pt SD 实例, 全覆盖)
        std::string pageText = std::string(tr(STR_SETTINGS_TITLE));
        for (int i = pageStartIndex; i < settingsCount && i < pageStartIndex + pageItems; ++i) {
          pageText += std::string(I18N.get((*currentSettings)[i].nameId));
          pageText += settingValueText(i);
        }
        // 按键提示与 render() 尾部同参: Back + Confirm(固定 STR_SELECT, 见 paint 尾部死三目) + 左右方向
        const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
        pageText += labels.btn1;
        pageText += labels.btn2;
        pageText += labels.btn3;
        pageText += labels.btn4;
        LOG_DBG("SET", "prewarm page glyphs: pageStart=%d chars=%u", pageStartIndex, (unsigned)pageText.size());
        renderer.prewarmFallbackFont(NOTOSANS_14_FONT_ID, pageText.c_str());
      } else {
        LOG_DBG("SET", "prewarm skipped: largest < 40KB");
      }
    }
  }

  // 版本号副标题: 国内构建(-DREGION_CN, env:e39p1_cn)在基础版本号后追加 "c" 后缀, 国外保持基础版本号。
  // [2026-11-27] OTA 测试环境(-DOTATEST_ENV, env:otatest / otatest_cn)右上角显示 OTATEST_LABEL
  //   ("otatest" / "otatest_cn", 由各自 env 在 platformio.ini 注入); 该分支优先于 REGION_CN。
  // 升级页 SystemUpdateActivity 仍显示 CROSSPOINT_VERSION 基础版本号(与服务器版本比对, 不加 "c")。
#ifdef OTATEST_ENV
  const std::string headerVersion = OTATEST_LABEL;
#elif defined(REGION_CN)
  const std::string headerVersion = std::string(CROSSPOINT_VERSION) + "c";
#else
  const std::string headerVersion = std::string(CROSSPOINT_VERSION);
#endif

  // [2026-12-01 取证插桩] header 桶计时段开始
  uint32_t t0 = millis();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_SETTINGS_TITLE),
                 headerVersion.c_str());
  profHeaderMs_ = millis() - t0;

  // [2026-08-04] 单页扁平列表:去掉分类 tabBar,列表区从 header 下方直接开始。
  const auto& settings = *currentSettings;
  const auto listRect =
      Rect{0, metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing, pageWidth,
           pageHeight - (metrics.topPadding + metrics.headerHeight + metrics.buttonHintsHeight +
                         metrics.verticalSpacing * 2)};
  // [2026-08-24] 改用 drawSettingsList: 选中行=整行黑底圆角+白字反白、未选=纯黑字无边框,
  //   与 SyncAppActivity 的列表选中/显示方式一致(取代 LyraTheme::drawList 的 1px 线框选中)。
  drawSettingsList(listRect, &profListTruncMs_, &profListTextMs_, &profListOtherMs_);

  // Draw help text
  const bool isSleepTimeout =
      (settingsCount > 0 && settings[selectedSettingIndex].nameId == StrId::STR_SLEEP_TIME);
  const bool isPowerOffTimeout =
      (settingsCount > 0 && settings[selectedSettingIndex].nameId == StrId::STR_POWER_OFF_TIMER);
  const auto confirmLabel = (isSleepTimeout || isPowerOffTimeout) ? tr(STR_SELECT) : tr(STR_SELECT);

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), confirmLabel, tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  t0 = millis();               // [2026-12-01 取证插桩] hints 桶计时段开始
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  profHintsMs_ = millis() - t0;
}

void SettingsActivity::render(RenderLock&&) {
  // [2026-10-14 修正] 设置页现在【跟随设备方向】渲染: 设备处 PortraitInverted 时, header / 列表 / 按钮提示
  //   整体经 rotateCoordinates 物理 180° 翻转显示(满足"翻转后设置界面与按钮立即翻转"的需求);
  //   列表首项(item 0, 即"页头")要落在视觉顶端, 由 drawSettingsList 在翻转时"自下而上"绘制保证(见该函数内说明)。
  //   (此前曾错误地强制设置页以 Portrait 正立渲染, 现撤销该特例。)

  // [2026-09-04 修复 popup 白底] 弹框激活时: 先把设置页作为【底层背景】画到 framebuffer
  //   (从 PhoneTransfer / CrossPointWebServerActivity 等子 Activity 返回后, framebuffer
  //   通常已被子 Activity 写成白色 —— 此时直接走 optionPopup.processRender() 会把弹框画在白底上,
  //   用户在子 Activity 之前看不到背景, 再次打开 popup 才暴露)。再让 processRender 在底层背景上
  //   叠加弹框 + displayBuffer: processRender 内部不 clearScreen, 只是覆盖绘制, 弹框矩形
  //   之下仍是设置页内容, 弹框矩形之外仍是设置页内容, 视觉上"保留背景"的 OptionPopup 行为恢复。
  if (optionPopup.isActive()) {
    paintUnderlyingContent();
    optionPopup.processRender(renderer, mappedInput);
    return;
  }

  // [2026-09-05] 开机密码数字弹框: 与 optionPopup 完全同路径 —— 先把设置页画回底层
  //   背景(paintUnderlyingContent 含 header/列表/按键提示), 再叠加数字弹框后一次推屏;
  //   弹框矩形之外仍是设置列表画面(背景保留, 非全白)。
  if (bootPwdPad_.isActive()) {
    paintUnderlyingContent();
    bootPwdPad_.render(renderer);
    renderer.displayBuffer();
    return;
  }

  // [2026-12-01 取证插桩] 帧起点清零 SD 字形 miss 计数(绘制态逐字 SD 读次数), 帧末读数进 prof 行
  //   —— 用于判定剩余 ~212ms 画帧是逐字 SD 读(overflow ring 未命中)还是纯 CPU 排版。与 RBPP 同款。
  sdFontDebugResetDrawGlyphMiss();
  const uint32_t profRenderStartMs = millis();
  paintUnderlyingContent();

  // [e39p1 去重影 2026-08-03] 同「页」(可见窗口)内选中移动 → 窗口化 GC(只闪选中行所在整列带,无残影、不整屏白闪)；
  // 跨页(整窗内容变化)/首帧 → 回退全屏 GC。drawList 选中行在可见窗口内的行号 = selectedIndex % pageItems。
  const auto& uiMetrics = UITheme::getInstance().getMetrics();
  const int listRectHeight =
      renderer.getScreenHeight() - (uiMetrics.topPadding + uiMetrics.headerHeight + uiMetrics.buttonHintsHeight +
                                    uiMetrics.verticalSpacing * 2);
  const int rowHeight = kSettingsRowHeight;  // Settings 传 nullptr subtitle → 用加大后的设置项行高
  const int pageItems = (rowHeight > 0) ? std::max(1, listRectHeight / rowHeight) : 1;
  // [诊断 2026-08-04] 打印窗口刷新决策的全部输入,便于分析"左缘白影"是否源于窗口未覆盖旧高亮:
  //   _prevSelIdx / selectedSettingIndex / oldRow / newRow / pageItems / rowHeight / listRect / 最终窗口。
  LOG_DBG("SET", "render window-check: prev=%d sel=%d pageItems=%d rowH=%d listH=%d",
          _prevSelIdx, selectedSettingIndex, pageItems, rowHeight, listRectHeight);
  uint32_t profEpdMs = 0;  // [2026-12-01 取证插桩] EPD 推屏(displayBuffer)耗时, 三分支各自打点
  if (_prevSelIdx >= 0 && (_prevSelIdx / pageItems == selectedSettingIndex / pageItems) && rowHeight > 0) {
    const int oldRow = _prevSelIdx % pageItems;
    const int newRow = selectedSettingIndex % pageItems;
    if (newRow != oldRow) {
      // [修复 去重影 2026-08-04] 原窗口化 DU 只刷选中列带:SSD1680 局部 DU 不完全放电,
      //   前一次选中的旧高亮在面板上残留 → 用户看到"重影/双影"。改为整屏 DU(diff):
      //   不闪(走 LUT_DU),且把整帧与 _prevFb 差分,旧高亮所在像素被驱动为白 → 彻底清干净。
      //   跨页/首帧本就用整屏 DU(diff) 且你未反馈那里有重影,印证整屏 DU 无残影;代价仅是
      //   每次移动多传整帧(约 8x SPI 量),但瓶颈是面板刷新(~409ms),体感无差。
      const uint32_t tEpd = millis();
      renderer.displayBuffer();
      profEpdMs = millis() - tEpd;
      LOG_DBG("SET", "move(old!=new)->FULL DU(diff): oldRow=%d newRow=%d", oldRow, newRow);
    } else {
      // 同一行(仅值变化,如切换 ON/OFF 文案):同样整屏 DU(diff),避免局部 DU 残影
      const uint32_t tEpd = millis();
      renderer.displayBuffer();
      profEpdMs = millis() - tEpd;
      LOG_DBG("SET", "move(same row)->FULL DU(diff): row=%d", newRow);
    }
  } else {
    const uint32_t tEpd = millis();
    renderer.displayBuffer();  // 内容变化/跨页 → 整屏 DU(diff) 不闪(与上面同路径,无残影)
    profEpdMs = millis() - tEpd;
    LOG_DBG("SET", "window: FULL displayBuffer (prev=%d sel=%d pageItems=%d rowH=%d)",
            _prevSelIdx, selectedSettingIndex, pageItems, rowHeight);
  }
  _prevSelIdx = selectedSettingIndex;
  // [2026-12-01 取证插桩] 与 RBPP render prof 同格式: total ≈ paint 各桶 + epd (+clearScreen 等零头);
  //   sdMiss = 本帧绘制态字形 SD 读次数(overflow ring 8 槽未命中才计)。设置页是 flash 字体,
  //   预期 sdMiss=0 —— 若非 0 说明有 UI 回退字形走到了 SD。
  LOG_DBG("SET", "render prof: header=%lums hints=%lums trunc=%lums text=%lums listOther=%lums sdMiss=%u epd=%lums total=%lums",
          profHeaderMs_, profHintsMs_, profListTruncMs_, profListTextMs_, profListOtherMs_,
          (unsigned)sdFontDebugGetDrawGlyphMiss(), profEpdMs, millis() - profRenderStartMs);
}
