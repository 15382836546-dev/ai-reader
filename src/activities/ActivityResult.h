#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

struct WifiResult {
  bool connected = false;
  std::string ssid;
  std::string ip;
  // 【2026-08-13】用户本次实际连上的密码。来源: WifiSelectionActivity 连接时用的 enteredPassword
  //   (可能是已保存密码, 也可能是"仅本次输入、未保存到 WIFI_STORE"的密码)。父界面在 WifiSelectionActivity
  //   退出(WiFi.mode(WIFI_OFF) 关掉射频)后需要自行重连, 必须用它而不是 WIFI_STORE——否则"未保存密码"那次
  //   连接会因 WIFI_STORE 里没有密码而重连失败。
  std::string password;
};

struct KeyboardResult {
  std::string text;
};

struct MenuResult {
  int action = -1;
  uint8_t orientation = 0;
  uint8_t pageTurnOption = 0;  // 自动翻页间隔(秒): 0=关, 2..60=每 N 秒翻页; 取消也回传当前值(等价于不改)
  // 【2026-09-12】TXT 阅读菜单"行距段距"选项回传: 索引 0=紧 / 1=常 / 2=宽。
  //   由父 Activity 写入 SETTINGS.lineSpacingPct(行距 7 档倍数档)与 SETTINGS.extraParagraphSpacing。
  //   默认 0 保证 PDF/EPUB 既有三参构造(不传本字段)行为不变。
  uint8_t lineSpacing = 0;
  // 【2026-11-11】EPUB 阅读菜单"跳转页"(GO_TO_PAGE)回传: PageJumpPopup 输入的【当前章节内】
  //   1-based 显示页(1..estimatedTotalPages)。-1 = 本菜单结果不涉及跳页(默认, 兼容既有调用)。
  //   消费方: EpubReaderActivity::onReaderMenuConfirm 的 GO_TO_PAGE 分支换算 0-based 落点。
  int jumpPage = -1;
};

struct ChapterResult {
  int spineIndex = 0;
  std::string anchor;
};

struct PercentResult {
  int percent = 0;
};

struct IntervalResult {
  uint32_t value = 0;
};

struct PageResult {
  uint32_t page = 0;
};

// 【2026-11-25 阅读菜单"文字设置"】TextSettingsPanelActivity 的回传负载: 面板内直接写
//   SETTINGS + saveToFile(设置本为全局), 阅读器只需知道"排版参数是否变了"以决定是否
//   触发一次性重排(EPUB: section.reset 走缓存校验自动重建; TXT: recomputeLayout +
//   rebuildIndex(true) 分帧重建)。取消/无变化时 layoutChanged=false, 零重排零落盘。
struct TextSettingsResult {
  bool layoutChanged = false;
};

// 【2026-11-26 本书字体】Book 模式 MyFontsActivity 的回传负载: 选择已写入本书 bookstyle.bin
//   sidecar 并即时生效(SdCardFontSystem 覆盖), 阅读器只需知道"字体是否变了"以决定是否
//   触发一次性重建(spec.fontId 变化 → SCT 缓存校验自动失效)。取消/未改动 changed=false。
struct BookFontResult {
  bool changed = false;
};

struct ProgressChangeResult {
  int spineIndex = 0;
  int page = 0;
  int totalPages = 0;
  std::string xpath;
  float percentage = 0.0f;
  bool hasSavedProgress = false;
};

enum class NetworkMode;

struct NetworkModeResult {
  NetworkMode mode;
};

struct FootnoteResult {
  std::string href;
};

struct FilePathResult {
  std::string path;
};

// 【作用】CloudBookDownloadActivity finish(按 Back 返回)时回传给 PhonePushActivity 的下载结果负载。
//         父界面据此判断"整轮全部成功"(doneCount==total 且 total>0)后主动刷新一次 getCloudList。
struct CloudDownloadResult {
  int doneCount = 0;  // 本轮下载成功(服务器 setTaskFinish 确认 code==1)的项数
  int total = 0;      // 本轮参与下载的总项数(doneCount==total 即整轮全部成功)
};

using ResultVariant =
    std::variant<std::monostate, WifiResult, KeyboardResult, MenuResult, ChapterResult, PercentResult, IntervalResult,
                 PageResult, ProgressChangeResult, NetworkModeResult, FootnoteResult, FilePathResult,
                 CloudDownloadResult, TextSettingsResult, BookFontResult>;

struct ActivityResult {
  bool isCancelled = false;
  ResultVariant data;

  explicit ActivityResult() = default;

  template <typename ResultType>
    requires std::is_constructible_v<ResultVariant, ResultType&&>
  // cppcheck-suppress noExplicitConstructor
  ActivityResult(ResultType&& result) : data{std::forward<ResultType>(result)} {}
};

using ActivityResultHandler = std::function<void(const ActivityResult&)>;
