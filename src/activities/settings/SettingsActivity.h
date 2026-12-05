#pragma once
#include <I18n.h>

#include <cstdint>  // [2026-12-01 取证插桩] uint32_t prof 计数器
#include <functional>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "activities/Activity.h"
#include "components/NumberPadPopup.h"  // [2026-09-05] 开机密码数字弹框(设置页内部浮层)
#include "components/OptionPopup.h"
#include "util/ButtonNavigator.h"

enum class SettingType { TOGGLE, ENUM, ACTION, VALUE, STRING };

enum class SettingAction {
  None,
  // [2026-09-10] 语言入口: 用户要求"在 Scan QR 之上展示语言设置", 仅暴露 EN/ZH/JP。
  Language,            // LanguageSelectActivity: EN / 中文 / 日本語 三选一
  RemapFrontButtons,
  ClearCache,
  FactoryReset,  // [2026-10-26] 恢复出厂设置: OptionPopup 二次确认 → FactoryResetActivity(删除+重启)
  BootPassword,
  Wifi,  // 打开 Wi-Fi 连接界面(WifiSelectionActivity), 放置于设备设置列表最开头

  // [2026-09-04] 首页 2x2 精简: 原首页的 Scan QR 与 Sync/App 二级页(SyncAppActivity)整体迁入设置列表。
  //   全部走 startActivityForResult(而非 activityManager 的 replaceActivity), 保证子页面按返回键
  //   【回到设置页】而不是回到首页 —— 与设置页既有动作项(Wi-Fi / 清缓存 / 开机密码)的返回栈行为一致。
  ScanQr,               // VRCodeActivity: 设备配对二维码(手机 App 扫码绑定后推送书籍)
  ScanQrReconfig,       // VRCodeActivity: 扫码重新配网(与 ScanQr 同 QR+BLE 流程, 仅页标题 / 二维码":wifiReset"后缀区分)
  TransferMethods,      // OptionPopup 子菜单: Phone/Computer/Other Transfer(聚合三种传书入口)
  VoiceToText,          // [2026-11-19] VoiceRecorderActivity: 语音转文字(录音→WAV→分段转写), 置于 Transfer Methods 正下方
  SyncConnectNetwork,   // WifiSelectionActivity(autoConnect=false): 连接网络
  SyncSavedNetworks,    // SavedNetworksActivity: 已保存网络列表(可选中切换)
  SyncPhoneTransfer,    // PhoneTransferActivity: 手机扫码传书(QR + Web 服务)
  SyncComputerTransfer, // CrossPointWebServerActivity(webDavMode=true): 电脑传书
  SyncOtherMethods,     // FullScreenMessageActivity: 其他传书方式(当前为占位提示, 无实际功能)
  SyncAppGuide,         // AppGuideActivity: 下载 App + 扫码绑定 + 联网配置指引
  SyncSystemUpdate,     // SystemUpdateActivity: 查更新 / 下载 / 重试
  MyFonts,              // [2026-11-23] MyFontsActivity: 我的字体(激活历史列表+一键切换, 用户要求在字体更新前)
  FontUpdate,           // [2026-11-10] FontUpdateActivity: 云端字体更新(列表项在 System Update 之前)
  SyncSdBluetooth,      // SdFileBleActivity: 手机经蓝牙浏览设备 SD 卡目录
};

struct SettingInfo {
  StrId nameId;
  SettingType type;
  uint8_t CrossPointSettings::* valuePtr = nullptr;
  std::vector<StrId> enumValues;
  std::vector<std::string> enumStringValues;  // runtime alternative to StrId enumValues (for SD card fonts etc.)
  SettingAction action = SettingAction::None;

  struct ValueRange {
    uint8_t min;
    uint8_t max;
    uint8_t step;
  };
  ValueRange valueRange = {};

  const char* key = nullptr;             // JSON API key (nullptr for ACTION types)
  StrId category = StrId::STR_NONE_OPT;  // Category for web UI grouping
  bool obfuscated = false;               // Save/load via base64 obfuscation (passwords)
  bool inTextSettings = false;           // Surfaced in the Text Settings screen; hidden from the flat Reader list

  // Direct char[] string fields (for settings stored in CrossPointSettings)
  size_t stringOffset = 0;
  size_t stringMaxLen = 0;

  // Dynamic accessors (for settings stored outside CrossPointSettings, e.g. KOReaderCredentialStore)
  std::function<uint8_t()> valueGetter;
  std::function<void(uint8_t)> valueSetter;
  std::function<std::string()> stringGetter;
  std::function<void(const std::string&)> stringSetter;

  SettingInfo& withObfuscated() {
    obfuscated = true;
    return *this;
  }

  SettingInfo& withTextSettings() {
    inTextSettings = true;
    return *this;
  }

  static SettingInfo Toggle(StrId nameId, uint8_t CrossPointSettings::* ptr, const char* key = nullptr,
                            StrId category = StrId::STR_NONE_OPT) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::TOGGLE;
    s.valuePtr = ptr;
    s.key = key;
    s.category = category;
    return s;
  }

  static SettingInfo Enum(StrId nameId, uint8_t CrossPointSettings::* ptr, std::vector<StrId> values,
                          const char* key = nullptr, StrId category = StrId::STR_NONE_OPT) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::ENUM;
    s.valuePtr = ptr;
    s.enumValues = std::move(values);
    s.key = key;
    s.category = category;
    return s;
  }

  static SettingInfo Action(StrId nameId, SettingAction action) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::ACTION;
    s.action = action;
    return s;
  }

  static SettingInfo Value(StrId nameId, uint8_t CrossPointSettings::* ptr, const ValueRange valueRange,
                           const char* key = nullptr, StrId category = StrId::STR_NONE_OPT) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::VALUE;
    s.valuePtr = ptr;
    s.valueRange = valueRange;
    s.key = key;
    s.category = category;
    return s;
  }

  static SettingInfo String(StrId nameId, char* ptr, size_t maxLen, const char* key = nullptr,
                            StrId category = StrId::STR_NONE_OPT) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::STRING;
    s.stringOffset = (size_t)ptr - (size_t)&SETTINGS;
    s.stringMaxLen = maxLen;
    s.key = key;
    s.category = category;
    return s;
  }

  static SettingInfo DynamicEnum(StrId nameId, std::vector<StrId> values, std::function<uint8_t()> getter,
                                 std::function<void(uint8_t)> setter, const char* key = nullptr,
                                 StrId category = StrId::STR_NONE_OPT) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::ENUM;
    s.enumValues = std::move(values);
    s.valueGetter = std::move(getter);
    s.valueSetter = std::move(setter);
    s.key = key;
    s.category = category;
    return s;
  }

  static SettingInfo DynamicString(StrId nameId, std::function<std::string()> getter,
                                   std::function<void(const std::string&)> setter, const char* key = nullptr,
                                   StrId category = StrId::STR_NONE_OPT) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::STRING;
    s.stringGetter = std::move(getter);
    s.stringSetter = std::move(setter);
    s.key = key;
    s.category = category;
    return s;
  }
};

class SettingsActivity final : public Activity {
  ButtonNavigator buttonNavigator;

  int selectedSettingIndex = 0;  // 0-based 索引,覆盖合并后的扁平 allSettings 列表
  int settingsCount = 0;

  // [e39p1 去重影 2026-08-03] 上一帧选中态,用于「同页选中移动」走窗口化 GC(displayWindow) 而非整屏刷新。
  // -1 表示尚无基准(首帧)→ 走全屏刷新。
  int _prevSelIdx = -1;

  // [2026-12-01 取证插桩] render prof 各桶耗时(RBPP 同款): paintUnderlyingContent 写入,
  //   render() 帧末随 prof 行一起打印。仅 uint32 计数器, 常驻开销 20 字节, 纯观测。
  uint32_t profHeaderMs_ = 0;     // header 绘制
  uint32_t profHintsMs_ = 0;      // 底部按键提示绘制
  uint32_t profListTruncMs_ = 0;  // 列表截断测宽(truncatedText)
  uint32_t profListTextMs_ = 0;   // 列表 drawText
  uint32_t profListOtherMs_ = 0;  // 列表其余(滚动条/选中条/值列文本构建+测宽)

  // [2026-12-01 字形预取·按页生命周期] RBPP 同款语义: 只背当前屏、翻页重背、退出释放。
  //   记录已预取的页首索引(-1=未预取); 页首变化或 mini 被外部释放时重新整批 prewarm。
  int prewarmedPageStart_ = -1;

  std::vector<SettingInfo> allSettings;  // [2026-08-13] 单页扁平: 截图上的 13 项设置
  const std::vector<SettingInfo>* currentSettings = nullptr;

  OptionPopup optionPopup;

  // [2026-09-05] 开机密码数字弹框: 设置页内部浮层(与 Power off Screen 同路径),
  //   背景 = paintUnderlyingContent() 重画的设置列表 —— 不再跳独立 BootPasswordActivity
  //   (独立 Activity 会被框架清屏, 看不到设置画面)。
  NumberPadPopup bootPwdPad_;

  void toggleCurrentSetting();
  void cyclePowerOffTimeout();  // [2026-09-18] 关机定时三态循环: 5分钟→15分钟→从不(Never)→5分钟
  void openBootPasswordPad();                           // 弹出开机密码数字弹框(两列 0~9)
  void onBootPasswordEntered(const std::string& code);  // 输入完成: 存 NVS + 结果弹框
  void rebuildSettingsLists();

  // [2026-08-24] 按 SyncAppActivity 的"选中/显示方式"绘制设置列表(选中=整行黑底圆角+白字反白,
  //   未选=纯黑字无边框); 取代 GUI.drawList 的 1px 线框选中。布局坐标复刻 drawList 同一套 Lyra 常量。
  // [2026-12-01 取证插桩] 出参为 RBPP 同款三桶耗时(trunc/text/other, ms), 传 nullptr 则不上报。
  //   纯观测、零行为差异: 截断/绘制逻辑与此前逐字节一致, 只是加了 millis() 打点。
  void drawSettingsList(Rect listRect, uint32_t* profTruncMs = nullptr, uint32_t* profTextMs = nullptr,
                        uint32_t* profOtherMs = nullptr);
  // 取设置项"值列"文本(ON/OFF/枚举值/分钟数/密码状态等); 空串=无值列。与 drawList rowValue lambda 一致。
  std::string settingValueText(int index) const;
  // [2026-09-04] 把整屏"header + 列表 + 按钮提示"的绘制体抽出, 不含 displayBuffer,
  //   供 render() 在 OptionPopup 弹出时作为【底层背景】重新绘制(修复从子 Activity 返回后
  //   framebuffer 是白色、popup 直接覆盖在白底上的 bug)。
  void paintUnderlyingContent();

  // [导航记录 2026-09-22] focusIndex: 静默重启恢复时由路由块经 goToSettings(idx) 传入, 进入后自动跳转到的
  //   列表项索引; 普通进入传 -1, 走默认首项。与 VRCodeActivity 的 returnListIndex_ 对应(父页记录子页时的索引,
  //   子页退出时回放, 父页恢复时定位)。
  int focusIndex_ = -1;

  // [2026-11-11 移除] 原 suppressExitHeapRestart_ 豁免标志已随 onExit 低堆静默重启闸门一并
  //   删除(退出设置不再重启, 入口 replaceActivity(EmptyActivity) 路过 onExit 无检查可豁免)。
 public:
  // [导航记录 2026-09-22] focusIndex: 静默重启恢复时由路由块传入, 进入后自动跳转到该列表项;
  //   普通进入(无恢复)传 -1, 走默认首项。
  explicit SettingsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, int focusIndex = -1)
      : Activity("Settings", renderer, mappedInput), focusIndex_(focusIndex) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
};
