#pragma once

// ===========================================================================
// FontUpdateActivity.h — "Font Update" 字体更新界面(设置列表 → System Update 之上)
// ---------------------------------------------------------------------------
// 【文件作用】
//   从设置列表 "Font Update"(字体更新, 用户 2026-11-10 要求加在 System Update 前面)进入。
//   流程(用户拍板的 UI/接口契约):
//     ① 语言列表(2026-11-11 v4 UI 方案 G: 上下竖排圆角卡片行, 行内左名右述; 数据源
//        kLangTable 语言表, 当前仅 "简体中文" 一行, 未来英/俄等在表尾追加) → 选中确认;
//     ② 按【系统升级(SystemUpdateActivity)的 Wi-Fi 逻辑】联网: 取 WIFI_STORE 已存凭据,
//        无凭据 → 提示"请先配置 Wi-Fi"; 连不上 → 提示"Wi-Fi connection failed";
//     ③ 访问 Http::GETFONTLIST(api/book/fontList?lang=zh-Hans, 访问方式照搬云端
//        ReaderApi::getUpdateInfo 的 HttpDownloader::fetchUrl 模式), 在 data[] 数组里取
//        size=="16" 的项(用户指定: "拿到数组里面的 size==16 的 url 去下载就可以");
//     ④ 下载到 SD 卡 /fonts/<title>/<title>_<size>.cpfont(用户指定路径与命名,
//        如 /fonts/NotoSansSC/NotoSansSC_16.cpfont); 下载走 .part 临时文件 →
//        FontInstaller::validateCpfontFile 魔数校验 → Storage.rename 原子落地;
//     ⑤ 成功后 FontInstaller::refreshRegistry() 刷新字体注册表 + 清 advance 缓存,
//        完成页(2026-11-13 方案 A, 无弹窗)显示 "Font installed!" 与重启提示,
//        仅确认键触发 ESP.restart()。
//   每次更新都是【全新覆盖】: 落地前先删旧的同名 .cpfont(对齐 System Update "每次整包重下"语义)。
//
// 【架构】照搬 SystemUpdateActivity 的异步范式(TaskWorker 常驻 pthread + shared_ptr ctx +
//   _prevFb 52KB 释放窗口), 不用 FontDownloadActivity 的"主线程同步下载 + 退出静默重启"老范式:
//   TLS/下载跑在 worker 里, loopTask 只轮询原子标记, 不碰看门狗边界。
//
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <atomic>  → std::atomic(下载进度/完成标记, worker 写 / UI 读无锁高频)。
//   <memory>  → std::shared_ptr / std::make_shared(ctx 在 worker 与 UI 线程间共享所有权, 防悬空)。
//   <mutex>   → std::mutex / std::lock_guard(保护 ctx 的"结果判定"字段)。
//   <string>  → std::string。
//   <vector>  → std::vector(文本换行暂未用, 保留)。
//   "activities/Activity.h"    → Activity 基类(onEnter/onExit/loop/render(RenderLock&&));
//                                 renderer / mappedInput 引用; requestUpdate()/finish()。
//   "components/themes/BaseTheme.h" → struct Rect{x,y,width,height}: langRowRect() 返回类型。
//                                 原经 OptionPopup.h → UITheme.h 传递引入; 2026-11-13 移除重启弹窗
//                                 后必须显式包含, 否则 .h 单独预处理报 'Rect' does not name a type。
//   "WifiCredentialStore.h"    → WIFI_STORE 宏(WifiCredentialStore::getInstance()):
//                                 load()/getCredentials()/getLastConnectedSsid()/findCredential()
//                                 取已存 Wi-Fi 凭据(NVS 后端, 主线程读, worker 只读拷贝)。
//   "FontInstaller.h"          → FontInstaller: validateCpfontFile(path)魔数校验 /
//                                 refreshRegistry()刷新字体注册表(构造需绑 registry 引用)。
//   "util/ButtonNavigator.h"   → ButtonNavigator: 按键导航(nextIndex/previousIndex/onNextRelease...)。
//   "SilentRestart.h"          → kNavSettings/kNavHome 路径常量 + recordNavigation():
//                                 onExit 重建 _prevFb 失败时, 先写返回目标再 silentRestart()。
// ===========================================================================

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "FontInstaller.h"
#include "SdCardFontSystem.h"  // sdFontSystem.registry(): FontInstaller 构造需绑全局字体注册表引用
#include "SilentRestart.h"
#include "WifiCredentialStore.h"
#include "activities/Activity.h"
#include "components/themes/BaseTheme.h"  // struct Rect: langRowRect() 返回类型(原由 OptionPopup.h 传递引入)
#include "util/ButtonNavigator.h"

// 【作用】字体列表请求/下载的共享上下文: 在 TaskWorker 后台 pthread 与 UI(loopTask)之间传递结果。
//         worker 只持有本结构(shared_ptr), 绝不引用 Activity 的 this —— 界面在加载途中被销毁
//         (Back 退出)时 worker 不会访问悬空指针。结果判定字段受 mtx 保护; 进度类高频字段用 atomic。
struct FontUpdateCtx {
  std::mutex mtx;                  // 保护下方"结果判定"字段。
  bool ready = false;              // worker 是否已完成 fetch(无论成败都置 true)。
  bool cancelled = false;          // Activity 已 onExit, worker 完成后丢弃结果、不搬迁。

  // fetch 结论(互斥, 锁内写/读):
  bool wifiNotConfigured = false;  // 无已存 Wi-Fi 凭据(主线程 startFetch 判定, 不起 worker)。
  bool wifiNotConnected = false;   // 有凭据但 connectSavedWifiBlocking 失败。
  bool fetchFailed = false;        // 已连网但接口失败/JSON 解析失败/code!=1。
  // [2026-11-11 v2 用户拍板] 字体更新一次下载【列表里全部字号】(不只 size==16):
  //   根因=fo.txt 阅读字体是 14 号, 旧逻辑只更 16 号 → 14 号老版无扩展 A 字符 → tofu。
  //   服务器列表按字号各放一项, fetch 全收、下载逐项落地。
  struct Item {
    std::string title;   // 家族名(如 "NotoSansSC"), 用于目录名/显示。
    std::string url;     // .cpfont 下载地址(必须以 ".cpfont" 结尾, 防列表混入其它资源)。
    std::string des;     // 描述(如 "官方字体", 显示用)。
    std::string sizeStr; // 字号(如 "14"/"16", 用于文件名 <title>_<size>.cpfont)。
  };
  std::vector<Item> items;         // 命中的全部字体项(空=接口成功但无可用项)。

  // 下载进度/结论(原子, worker 写 / UI 读):
  std::atomic<int> progressPct{0};      // 下载百分比 0~100(全局: 已完成项+当前项内)。
  // [2026-11-11 v3 UI Option B 用户拍板] 逐项独立进度条列表渲染所需状态:
  std::atomic<int> itemProgressPct{0};  // 当前项内百分比 0~100(worker progress 回调写)。
  std::atomic<int> downloadIndex{-1};   // 当前正在下载的项下标(-1=尚未开始)。
  std::atomic<int> doneCount{0};        // 已完成(rename 落地)的项数。
  // [2026-11-11 用户指令] 下载字节量(进度条下的文字改显"已下载 / 总大小 MB"):
  //   progress 回调逐块写入; totalBytes=0 表示服务端未给总长(Content-Length 缺失) → UI 只显已下载。
  std::atomic<size_t> downloadedBytes{0};
  std::atomic<size_t> totalBytes{0};
  std::atomic<bool> downloadDone{false};     // 下载+校验+rename+刷新注册表 全部成功。
  std::atomic<bool> downloadFailed{false};   // 下载/校验/落盘 任一步失败。
  std::atomic<bool> downloadFileError{false};// FILE_ERROR 细分: 本地 SD 写盘失败(SD 未挂载等)。
  std::atomic<bool> downloadAborted{false};  // 用户按 Cancel → downloadToFileResume 返回 ABORTED。
  // 中止标志: onExit(UI 线程)置 true, HttpDownloader(worker 线程)读。必须是普通 bool ——
  // HttpDownloader 的 cancelFlag 形参是 bool*, std::atomic<bool>* 不能隐式转换。
  bool cancel = false;

  // 首次下载清理标志: fetch 成功后置 true, downloadTrampoline 开头清一次残留 .part
  // (防"上次会话中断的旧 part + 本次 Range 续传"错位拼接); 下载失败重试时为 false, 保留 partial 续传。
  bool purgePart = true;

  // Wi-Fi 凭据: 主线程(startFetch)从 WIFI_STORE 解析好拷入, worker 只读、不碰存储。
  std::string ssid;
  std::string password;
  bool hasCred = false;

  // [2026-11-11 v4 UI 方案 G] 本轮 fetch 的语言代码(fontList 接口 lang 参数, 如 "zh-Hans"):
  //   主线程 startFetch 从语言表(kLangTable)按焦点行写入, worker 只读
  //   (LOADING 期间 UI 不会改它, 无需锁/原子)。
  std::string langCode;

  // [对齐 SystemUpdateActivity] uiPhase: 0=网络期(_prevFb 已释放, 堆最大可用);
  // 1=UI 渲染期(displayBuffer 可能重建 _prevFb ~52KB)。worker 在 TLS 握手/下载启动前等它回 0。
  std::atomic<int> uiPhase{0};
};

class FontUpdateActivity final : public Activity {
 public:
  // 【作用】构造 FontUpdateActivity 实例, 只把名字 + renderer/mappedInput 透传给基类。
  //   [对齐 SystemUpdateActivity 导航记录解耦] returnNavPath / returnListIndex 由调用方
  //   (设置列表传 kNavSettings + selectedSettingIndex)传入, 供 onExit 触发静默重启时
  //   恢复到设置列表并定位到本项(而非写死回主页)。
  // 【入参】renderer        —— 墨水屏渲染器引用;
  //         mappedInput     —— 输入映射管理器引用;
  //         returnNavPath   —— 退出驱动重启时回到的"上一个页面"路径常量(默认 kNavSettings);
  //         returnListIndex —— 该页面列表的选中项 0-based 索引(默认 -1=非列表/无选中)。
  // 【返回值】无(构造函数)。
  explicit FontUpdateActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                              const char* returnNavPath = kNavSettings, int32_t returnListIndex = -1)
      : Activity("FontUpdate", renderer, mappedInput),
        fontInstaller_(sdFontSystem.registry()),
        returnNavPath_(returnNavPath),
        returnListIndex_(returnListIndex) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

  // 下载/联网期间禁止自动休眠(联网数秒~数十秒, 休眠会掐断 TLS); 语言列表/完成页允许。
  bool preventAutoSleep() override {
    return state_ == State::LOADING || state_ == State::DOWNLOADING;
  }
  // 进度轮询需要比默认 loop 延时更快的节拍(否则进度档变化感知迟钝)。
  bool skipLoopDelay() override { return true; }

 private:
  // 界面状态机
  enum class State {
    LANG_LIST,    // 语言列表(方案 G: 竖排圆角行, 行内左名右述): Confirm → 开始检查更新。
    LOADING,      // 联网 + 拉取 fontList + 解析(worker 中)。
    DOWNLOADING,  // 下载 .cpfont 到 .part → 校验 → rename 落地(worker 中), UI 显示进度条。
    DONE,         // 更新完成: "Font installed!" + 页面下方重启提示; 仅 Confirm 键触发重启。
    FAILED,       // 失败: failTitle_ 主行 + failHint_ 副行; Confirm=Retry / Back=回语言列表。
  };

  // [2026-11-11 v2 已退役] 不再按 size==16 过滤: fetch 收集列表里全部 .cpfont 项逐一下载
  //   (根因=只更 16 号时 14 号阅读字体仍老版缺字)。保留常量仅为历史参考。
  static constexpr const char* kTargetFontSize = "16";
  // [2026-11-11 v4 已退役] kFontLangCode("zh-Hans") 常量删除: 语言代码改由语言表
  //   (FontUpdateActivity.cpp 的 kLangTable)按焦点行提供, 经 ctx_->langCode 传入 worker
  //   —— 支持未来多语言(英/俄等)各自拉取各自的列表。
  // [2026-11-11 已退役] 落盘根不再硬编码 /fonts: 改用 FontInstaller::buildFontPath 选根
  //   (既有安装根优先, 见 downloadTrampoline 注释)。保留常量仅为历史参考/未来诊断用。
  static constexpr const char* kFontsRoot = "/fonts";

  State state_ = State::LANG_LIST;
  std::shared_ptr<FontUpdateCtx> ctx_;   // worker/UI 共享上下文。
  bool resultAdopted_ = false;           // fetch 结果是否已搬迁(每轮查询只执行一次)。
  FontInstaller fontInstaller_;          // 魔数校验 + refreshRegistry(绑 sdFontSystem.registry())。
  ButtonNavigator buttonNavigator_;      // 语言列表按键导航。
  int selectedIndex_ = 0;                // 语言列表焦点行(方案 G 竖排行, 0-based; 表仅 1 行时恒 0)。

  // FAILED 态文案: failTitle_(粗体主行) / failHint_(常规副行, 可空)。
  std::string failTitle_;
  std::string failHint_;
  // 失败来源: true=下载阶段(Confirm 重走下载, partial 续传); false=fetch 阶段(Confirm 重走查询)。
  bool failIsDownload_ = false;

  // 下载进度 10% 一档重绘节流(e-ink 刷新贵, 档内不重绘): lastPctBucket_ 0~10。
  int lastPctBucket_ = -1;

  // [对齐 SystemUpdateActivity] _prevFb(差分基准帧 ~52KB)释放窗口追踪。
  bool prevFbReleased_ = false;    // _prevFb 当前是否处于释放态。
  bool prevFbReallocated_ = false; // 渲染曾把它重建回来(onExit 需 ensure+全清恢复)。

  // [对齐 SystemUpdateActivity] 释放窗口驱动: 进入 LOADING/DOWNLOADING 时记 enterMs_ 并置
  // pendingStartFetch_/pendingStartDownload_, 由 loop() 在"首帧渲染完成(renderDoneSeq_ 前进)
  // + 延时 kReleasePrevFbDelayMs"后才释放 _prevFb 并提交 worker, 让 TLS 握手在堆最充裕时进行。
  unsigned long enterMs_ = 0;
  bool pendingStartFetch_ = false;
  bool pendingStartDownload_ = false;
  std::atomic<uint32_t> renderDoneSeq_{0};  // render() 收尾(displayBuffer 后)+1。
  uint32_t seqAtArm_ = 0;                    // 进入 LOADING/DOWNLOADING 时的 seq 快照(>它=该帧已画完)。

  // [导航记录] 返回目标: 由调用方传入(设置列表传 kNavSettings + selectedSettingIndex)。
  const char* returnNavPath_;
  int32_t returnListIndex_;

  // ── 后台 worker(静态, 不持有 this) ──────────────────────────────────────────
  // 【作用】fetch worker: 确保 Wi-Fi 已连(未连则 connectSavedWifiBlocking)→ ReaderApi::getFontList
  //         → 解析 data[] 找 size==kTargetFontSize 的项 → 锁内写结论 + 置 ready。全程不引用 this。
  // 【入参】arg — std::shared_ptr<FontUpdateCtx>*(堆上), worker 取得后持有共享所有权直到返回。
  // 【返回值】nullptr。
  static void* fetchTrampoline(void* arg);

  // 【作用】下载 worker: 确保 Wi-Fi 已连 → DNS 预热 → 清旧文件 → downloadToFileResume 拉 .cpfont
  //         到 .part → validateCpfontFile 魔数校验 → Storage.rename 落地 → refreshRegistry。
  //         进度经 progressPct 回报; 结论置 downloadDone/downloadFailed/downloadAborted。
  // 【入参】arg — std::shared_ptr<FontUpdateCtx>*(堆上)。
  // 【返回值】nullptr。
  static void* downloadTrampoline(void* arg);

  // ── UI 线程侧 ──────────────────────────────────────────────────────────────
  // 【作用】开始一轮"检查更新"(语言列表按 Confirm / FAILED 按 Retry 的 fetch 路径):
  //         解析 Wi-Fi 凭据拷入 ctx(无凭据直接 FAILED, 不起 worker —— 用户指定"未配置就提示"),
  //         复位结论字段, 状态切 LOADING 并记释放窗口参数(pendingStartFetch_ + enterMs_ + seqAtArm_)。
  // 【入参】无。【返回值】无。
  void startFetch();

  // 【作用】发起下载(fetch 成功命中字体后自动进入): 复位下载原子标记, 状态切 DOWNLOADING 并记
  //         释放窗口参数; 真正的 worker 提交由 loop() 在 _prevFb 释放后完成(pendingStartDownload_)。
  // 【入参】无。【返回值】无。
  void startDownload();

  // 【作用】loop() 每帧调用: fetch worker 完成且未被取消时, 按结论切换状态
  //         (found→startDownload / 各失败→FAILED), 并填 failTitle_/failHint_ 文案。
  // 【入参】无。【返回值】bool —— true=本帧已采纳结果并切状态。
  bool adoptFetchResult();

  // 【作用】语言列表行(2026-11-11 v4 UI 方案 G: 上下竖排圆角卡片行)的几何区域:
  //         render 画行与 loop 判定"点中行=选中/确认"共用同一份计算, 两处坐标永不漂移。
  // 【入参】index —— 语言表 0-based 行号(纵向, 0 = 最上一行)。
  // 【返回值】Rect —— 该行逻辑坐标(内容区顶下方 kLangListTopGap 起, 逐行向下排)。
  Rect langRowRect(int index) const;
};
