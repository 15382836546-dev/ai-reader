#include "FontUpdateActivity.h"

#include <Arduino.h>      // ESP.restart(): [2026-11-11 v1 UI] 下载完成"立刻重启"普通重启回主页
#include <ArduinoJson.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>    // 全局 display: release/ensure/getPrevFrameBuffer/forceFullClearNext()
#include <HalStorage.h>    // Storage: mkdir/exists/remove/rename(SD 卡落盘)
#include <I18n.h>          // tr(id) 宏: 展开为 I18n::getInstance().get(StrId::id)
#include <Logging.h>
#include <WiFi.h>          // WiFi.status()/localIP()/hostByName()

#include <esp_heap_caps.h> // heap_caps_get_largest_free_block: 释放 _prevFb 前后打印最大连续块

#include "I18nKeys.h"
#include "MappedInputManager.h"
#include "SdCardFontSystem.h"
#include "components/UITheme.h"        // GUI.drawHeader/drawList/drawProgressBar/drawButtonHints + metrics
#include "fontIds.h"                   // UI_12_FONT_ID
#include "network/HttpDownloader.h"    // downloadToFileResume + DownloadError 枚举
#include "network/ReaderApi.h"         // ReaderApi::getFontList(阻塞 TLS, 必须在 pthread 调)
#include "network/TaskWorker.h"        // TaskWorker::instance().submit(常驻 pthread, 避免运行时建线程)
#include "network/WifiReconnect.h"     // connectSavedWifiBlocking/wifiRequestActive/wifiScheduleDeferredOff
#include "util/TaskWatchdog.h"         // resetTaskWatchdogIfSubscribed(): 阻塞轮询期间喂任务看门狗(TWDT=5s)

// 日志标签 + Wi-Fi 延迟关闭宽限期(与 SystemUpdateActivity 保持一致: 10s)。
static constexpr char TAG[] = "FontUpdate";
static constexpr unsigned long kWifiDeferMs = 10000;

// DNS 就绪等待的最长时间(仅用于"刚连上 Wi-Fi 就发起 HTTPS"的场景, 详见 waitDnsReady 注释)。
static constexpr unsigned long kDnsReadyTimeoutMs = 8000;

// [2026-11-11 v4 UI 方案 G, 用户拍板] 语言列表几何: 上下竖排圆角卡片行, 行内左右结构
//   (左 = 语言名, 右 = 该语言的字体描述), 选中行粗框 + 行尾 '>' 箭头。
//   [2026-11-11 v5 用户反馈"上下左右边距太小"] 行高 52 → 60: CJK fallback 行名(42px 行盒)
//   上下各得 ~9px 留白(52 时仅 5px)。
static constexpr int kLangRowHeight = 60;   // 单行卡高
static constexpr int kLangRowGap = 10;      // 行间距
static constexpr int kLangListTopGap = 36;  // 列表首行距内容区顶(header+verticalSpacing 之下)的距离

// [2026-11-11 v4 UI 方案 G] 语言表: 语言列表的唯一数据源。未来加语言(英/俄等)直接在表尾
//   追加一行, UI 按表长自适应渲染/命中 —— 单语言也不会有大卡片占满屏的问题。
//   注意: 西里尔字母不在现有 notosanssc_ui_14 烘焙字库 intervals 内, 上俄语项前需扩烘焙
//   区间重出字体(fontconvert.py --additional-intervals 加 0x0400-0x04FF), 或先以英文转写
//   "Russian" 显示, 否则画 .notdef 菱形。
struct LangEntry {
  const char* name;  // 显示名(语言自身文字, 不翻译)
  const char* code;  // fontList 接口的 lang 参数(如 "zh-Hans")
};
static constexpr LangEntry kLangTable[] = {
    {"简体中文", "zh-Hans"},
    // {"English", "en"},
    // {"Русский", "ru"},   // 需先扩烘焙字库(见上注释)
};
constexpr int kLangCount = static_cast<int>(sizeof(kLangTable) / sizeof(kLangTable[0]));

// [2026-11-11 v3 已退役] 旧版"单根总进度条"(contentSidePadding + extra 左右边距)已由
//   Option B 逐项进度条列表替代(进度条画在项卡片内部, 边距由列表布局决定)。
//   v1 曾为 +10px、v2 曾为 +30px 的 kDownloadBarSideMarginExtra 常量随之删除。

// ---------------------------------------------------------------------------
//  purgeFontAdvanceCache —— 字体更新落地后清空 SD 卡 advance 度量缓存目录。
//
//  【作用】删除 /.aireader/fontadv/ 下全部缓存文件(SdCardFont.cpp kAdvCacheDir, 按字体
//          内容 hash 键控的 advance/度量缓存)。用户拍板的下载完成流程: 下载好 → 清缓存 →
//          弹"重启"确认(单键) —— 确保重启后绝无旧度量残留, 全部按新字体重建。
//          (缓存文件本就按新内容 hash 键控, 旧文件不会被读; 清掉是按用户要求的兜底 +
//          顺带回收 SD 空间。) 删除失败不阻断(缓存非关键路径, 重启后会重新生成)。
//  【入参】无。【返回值】无。调用时机: UI 线程采纳 downloadDone 时(refreshRegistry 之后)。
//  ---------------------------------------------------------------------------
static void purgeFontAdvanceCache() {
  constexpr char kAdvCacheDir[] = "/.aireader/fontadv";
  // 作用: Storage.open(path) -> HalFile —— 打开目录句柄; 不可读/非目录直接返回(无卡等)。
  HalFile dir = Storage.open(kAdvCacheDir);
  if (!dir || !dir.isDirectory()) return;
  char nameBuffer[64];
  int removed = 0;
  while (true) {
    // 作用: HalFile::openNextFile() -> HalFile —— 逐项枚举目录条目; 空返回 nullptr 结束。
    HalFile entry = dir.openNextFile();
    if (!entry) break;
    if (entry.isDirectory()) {  // 只删文件; 子目录(当前版本没有)保留
      entry.close();
      continue;
    }
    entry.getName(nameBuffer, sizeof(nameBuffer));
    entry.close();
    if (nameBuffer[0] == '.') continue;  // 跳过 macOS 资源叉(._*)等隐藏文件
    char path[96];
    snprintf(path, sizeof(path), "%s/%s", kAdvCacheDir, nameBuffer);
    // 作用: Storage.remove(path) -> bool —— 删除文件(不存在返回 false, 无害)。
    if (Storage.remove(path)) ++removed;
  }
  LOG_INF(TAG, "purged %d font advance cache file(s) in %s", removed, kAdvCacheDir);
}

// 首帧渲染完成后才释放 _prevFb 的延迟(ms)。值取 1500 与 SystemUpdateActivity /
// PhoneTransferActivity / CloudBookDownloadActivity 对齐: 进入界面先刷首帧, 给首帧充分时间
// 推到面板再回收 52KB 差分基准帧; 释放过早会打断首帧差分。释放成功后才起 worker。
static constexpr unsigned long kReleasePrevFbDelayMs = 1500;

// 【作用】从 URL 里取出主机名, 供 DNS 预热探测用: "https://host/path?q=1" -> "host"。
//         (与 SystemUpdateActivity.cpp 同款实现; 该处为文件 static, 无法跨文件复用。)
// 【入参】url —— 完整 URL(可带 scheme / 端口 / path / query)。
// 【返回值】std::string —— 主机名; 无 scheme 时返回从开头到第一个分隔符为止的部分。
static std::string hostFromUrl(const std::string& url) {
  const std::string scheme = "://";
  const auto p = url.find(scheme);
  const size_t start = (p == std::string::npos) ? 0 : p + scheme.size();  // 跳过 "scheme://"
  // 主机名终止符: path / 端口 / query / fragment 任一。
  const size_t end = url.find_first_of("/:?#", start);
  return (end == std::string::npos) ? url.substr(start) : url.substr(start, end - start);
}

// 【作用】连上 Wi-Fi 后, 轮询解析 host 直到成功(或超时), 确认 DNS 子系统真正可用。
//   【为什么需要】"刚拿到 IP、ARP/DNS 尚未就绪 → hostByName 报 -54"的竞态窗口
//   (根因分析见 SystemUpdateActivity.cpp 的 waitDnsReady 注释, 2026-09-04 现场日志实证)。
//   Wi-Fi 本就已连(热连接)时, 首次解析通常即命中 LwIP DNS 缓存, 开销可忽略。
// 【入参】host —— 要解析的主机名(取下载 URL 的 host); timeoutMs —— 最长等待毫秒。
// 【返回值】bool —— true=DNS 已能成功解析; false=host 为空或超时仍失败。
static bool waitDnsReady(const std::string& host, const char* tag,
                         unsigned long timeoutMs = kDnsReadyTimeoutMs) {
  if (host.empty()) {
    LOG_ERR(tag, "waitDnsReady: empty host, skip");
    return false;
  }
  const unsigned long startMs = millis();
  while (millis() - startMs < timeoutMs) {
    IPAddress ip;
    // 作用: WiFi.hostByName(host, ip) -> int —— 阻塞解析域名; 可靠判据是返回非 0
    //   且 ip != 0.0.0.0(失败时返回 EAI/err_t 码可能是正数, 与成功值 1 撞车, 见
    //   SystemUpdateActivity.cpp 注释)。
    if (WiFi.hostByName(host.c_str(), ip) != 0 && ip != IPAddress(0, 0, 0, 0)) {
      LOG_INF(tag, "dns ready: %s -> %s (waited %lu ms)", host.c_str(), ip.toString().c_str(),
              millis() - startMs);
      return true;
    }
    delay(250);  // 小步进轮询: 给 ARP / DHCP / DNS 落定的时间
    yield();     // 让出 CPU, 让 WiFi/LwIP 任务推进
    // 作用: resetTaskWatchdogIfSubscribed() 喂任务看门狗(TWDT=5s), 阻塞轮询必须周期调用。
    resetTaskWatchdogIfSubscribed();
  }
  LOG_ERR(tag, "dns not ready after %lu ms: %s", timeoutMs, host.c_str());
  return false;
}

// 【作用】worker 侧"_prevFb 释放"闸门: 渲染(displayBuffer)会按需把已释放的 _prevFb(~52KB
//         差分基准帧)重新分配回来; 若 TLS 握手与这次 52KB 分配交错, 300KB 无 PSRAM 堆会被
//         打散 → wolfSSL 握手 -112/-342。worker 提交前 loop() 已释放 _prevFb 并置 uiPhase=0,
//         本函数只在"恰好有渲染在途"时兜底等待。超时(10s)放行——宁可冒一次握手失败也不卡死。
// 【入参】ctx —— 共享上下文(读 uiPhase / cancelled)。
// 【返回值】无。
static void waitPrevFbReleased(FontUpdateCtx& ctx) {
  for (int w = 0; w < 200 && !ctx.cancelled && ctx.uiPhase.load() != 0; ++w) {
    delay(50);
    yield();
    resetTaskWatchdogIfSubscribed();
  }
  if (!ctx.cancelled && ctx.uiPhase.load() != 0) {
    LOG_ERR(TAG, "waitPrevFbReleased timeout (uiPhase still 1), proceed anyway");
  }
}

// ===========================================================================
// 生命周期
// ===========================================================================

void FontUpdateActivity::onEnter() {
  Activity::onEnter();
  ctx_ = std::make_shared<FontUpdateCtx>();
  state_ = State::LANG_LIST;
  selectedIndex_ = 0;
  requestUpdate();  // 先刷语言列表首帧(无网络动作, _prevFb 保持, 正常差分/首帧全清)
}

void FontUpdateActivity::onExit() {
  // 标记取消: worker 看到后丢弃结果 / 中止下载, 不访问已销毁的界面。
  if (ctx_) {
    ctx_->cancelled = true;
    ctx_->cancel = true;
  }
  // [2026-11-11 用户指令, 与 SystemUpdateActivity 同款] 退出即回收会话堆, 【不静默重启】:
  //   ctx_ 持有本轮 TLS/JSON/下载上下文(JsonDocument 内存池 + std::string), 回收后直接返回
  //   设置页。worker 侧持有 shared_ptr 副本, cancel 已置位, worker 收尾后自动释放, 无悬空。
  ctx_.reset();
  // [对齐 SystemUpdateActivity] 下载/联网期间释放了 _prevFb(~52KB), 退出前必须重建,
  //   否则下一界面差分刷新拿不到基准 → 残影/黑屏。
#ifdef FLASH_SOFT_DU
  // 黑基常开构建: 退出【不关】黑基(下一页无缝衔接黑基差分); 幂等回收一次 _prevFb 作防御。
  display.releasePrevFrameBuffer();
  prevFbReleased_ = false;
  prevFbReallocated_ = false;
#else
  // 必须先退出黑基模式再 ensure: 黑基开着时推屏走黑基分支(拿黑台账差分), 而 ensure 重建的
  //   _prevFb 是全白, 两套基准错位(对齐 SystemUpdateActivity::onExit)。
  display.setBlackBaseMode(false);
  if (prevFbReleased_ || prevFbReallocated_) {
    // 作用: display.ensurePrevFrameBuffer() -> bool —— 重建 52KB 差分基准帧; 失败=堆碎片。
    if (display.ensurePrevFrameBuffer()) {
      // 重建的基准=全白, 必须全清防残留(黑闪 LUT_GC ~880ms, 对齐 SystemUpdate 2026-11-06 改法)。
      display.forceFullClearNext();
      LOG_INF(TAG, "restored _prevFb on exit (FontUpdate, GC full refresh armed)");
    } else {
      // [2026-11-11 用户指令] 退出不再静默重启, 回收内存后直接返回设置页(与 SystemUpdateActivity
      //   同款): ctx 已在上方 reset(大块堆已回收), 下一页首帧 displayBuffer 按需重试 ensure
      //   通常能成功; 即便基准暂时缺失, 设置页全幅重绘兜底, 不值得为它重启整机。
      LOG_ERR(TAG, "ensurePrevFrameBuffer failed on exit, ctx released, return without restart");
      // 不 return: 落到下方 prevFbReleased_/prevFbReallocated_ 复位 + 正常退出链路。
    }
    prevFbReleased_ = false;
    prevFbReallocated_ = false;
  }
#endif
  // 本界面生命周期内唯一的 Wi-Fi 关闭点: 退出后排 10s 宽限期关闭(秒级重进可省一次重连)。
  wifiScheduleDeferredOff(kWifiDeferMs);
  Activity::onExit();
}

// ===========================================================================
// 后台 worker
// ===========================================================================

// 【作用】fetch worker(TaskWorker pthread): 确保 Wi-Fi 已连 → ReaderApi::getFontList(ctx->langCode)
//         → 解析 data[] 收集全部 .cpfont 项 → 锁内写结论 + 置 ready。全程不引用 this。
// 【入参】arg — std::shared_ptr<FontUpdateCtx>*(堆上)。
// 【返回值】nullptr。
void* FontUpdateActivity::fetchTrampoline(void* arg) {
  std::unique_ptr<std::shared_ptr<FontUpdateCtx>> holder(
      reinterpret_cast<std::shared_ptr<FontUpdateCtx>*>(arg));
  std::shared_ptr<FontUpdateCtx> ctx = std::move(*holder);

  // TLS 握手前等 uiPhase 回 0(_prevFb 已释放); loop 释放后才提交本 worker, 通常立即通过。
  waitPrevFbReleased(*ctx);

  // ── 0. Wi-Fi 连接判定(凭据已由主线程拷入 ctx, worker 只读) ──
  if (!(WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0))) {
    // 作用: connectSavedWifiBlocking(ssid, password, tag, timeoutMs) -> bool ——
    //   扫描先行 + 阻塞轮询连接已存 SSID; 成功=WL_CONNECTED + 拿到非 0 IP。
    if (!connectSavedWifiBlocking(ctx->ssid, ctx->password, TAG, 20000)) {
      LOG_ERR(TAG, "font fetch: Wi-Fi connect failed");
      std::lock_guard<std::mutex> lk(ctx->mtx);
      ctx->wifiNotConnected = true;
      ctx->ready = true;
      return nullptr;
    }
  }

  // ── 1. 拉取字体列表(阻塞 TLS, 必须在 pthread 上下文) ──
  // 作用: ReaderApi::getFontList(lang) -> std::string(原始 JSON; 空串=网络失败/超时)。
  //   [v4 方案 G] lang 来自 ctx->langCode(主线程 startFetch 按焦点行写入), 单语言时即 "zh-Hans"。
  const std::string json = ReaderApi::getFontList(ctx->langCode);
  LOG_DBG(TAG, "getFontList:%s", json.c_str());

  bool apiOk = false;  // 接口本身成功(code==1 且 JSON 可解析; 与"是否命中字体"独立)
  if (!json.empty()) {
    // 作用: deserializeJson(doc, json) -> DeserializationError —— 把响应解析进内存池。
    JsonDocument doc;
    if (deserializeJson(doc, json) == DeserializationError::Ok) {
      const int code = doc["code"] | 0;  // 顶层 code: 1=请求成功。
      if (code == 1) {
        apiOk = true;
        // [2026-11-11 v2 用户拍板] 收集 data[] 里【全部可用字体项】(不再只挑 size==16):
        //   根因=fo.txt 阅读字体是 14 号, 旧逻辑只更新 16 号 → 14 号老版无扩展 A 字符 → tofu。
        //   下载逐项落地(finalPath 按 <title>_<size>.cpfont 天然互不覆盖)。
        std::lock_guard<std::mutex> lk(ctx->mtx);
        for (JsonObject obj : doc["data"].as<JsonArray>()) {
          // size 字段兼容字符串("16")与数字(16)两种下发形态。
          std::string sz;
          if (obj["size"].is<const char*>()) {
            sz = obj["size"] | "";
          } else if (obj["size"].is<int>()) {
            sz = std::to_string(obj["size"].as<int>());
          }
          const char* t = obj["title"];
          const char* u = obj["url"];
          const char* d = obj["des"];
          FontUpdateCtx::Item it;
          it.title = t ? t : "";
          it.url = u ? u : "";
          it.des = d ? d : "";
          it.sizeStr = sz;
          // 防御: title/size/url 任一为空、或 url 不是 .cpfont 资源的项不可用, 跳过。
          if (it.title.empty() || it.sizeStr.empty() || it.url.empty()) continue;
          if (it.url.size() <= 7 || it.url.compare(it.url.size() - 7, 7, ".cpfont") != 0) continue;
          ctx->items.push_back(std::move(it));
        }
        if (ctx->items.empty()) {
          LOG_INF(TAG, "fontList: no usable .cpfont entries");
        } else {
          LOG_INF(TAG, "fontList: %u usable entries", (unsigned)ctx->items.size());
        }
      }
    }
  }
  if (!apiOk) LOG_ERR(TAG, "fontList fetch failed (json empty=%d)", json.empty() ? 1 : 0);

  // ── 2. 写结论 + 置 ready(锁内; UI 线程 adoptFetchResult 同锁读) ──
  std::lock_guard<std::mutex> lk(ctx->mtx);
  if (!apiOk) {
    ctx->fetchFailed = true;  // 网络/解析/code 异常 → UI 显示"无法获取字体列表"
  }
  // else: items 已填(空=接口成功但无命中 → UI 显示"无可用字体")
  ctx->ready = true;
  return nullptr;
}

// 【作用】下载 worker(TaskWorker pthread): 确保 Wi-Fi 已连 → DNS 预热 → 建目录/清旧文件 →
//         downloadToFileResume 拉 .cpfont 到 <final>.part → validateCpfontFile 魔数校验 →
//         Storage.rename 原子落地。进度经 progressPct 回报; 结论置 downloadDone/Failed/Aborted。
//         (注册表刷新 refreshRegistry 不在这里做 —— 由 UI 线程在 loop() 采纳 downloadDone 时
//         调 fontInstaller_.refreshRegistry(), 保证对全局注册表的写只在 loopTask 上下文发生。)
// 【入参】arg — std::shared_ptr<FontUpdateCtx>*(堆上)。
// 【返回值】nullptr。
void* FontUpdateActivity::downloadTrampoline(void* arg) {
  std::unique_ptr<std::shared_ptr<FontUpdateCtx>> holder(
      reinterpret_cast<std::shared_ptr<FontUpdateCtx>*>(arg));
  std::shared_ptr<FontUpdateCtx> ctx = std::move(*holder);

  // TLS 握手(DNS 预热 + downloadToFileResume 内部握手)前等 uiPhase 回 0(_prevFb 已释放)。
  waitPrevFbReleased(*ctx);

  // 作用: 下载前确保 Wi-Fi 已连(未连则兜底重连; 连不上 → 标失败返回)。
  //   正常路径下 fetch 阶段已连上且界面存活期间射频常开, 本分支通常不触发。
  if (!(WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0))) {
    LOG_INF(TAG, "font download: Wi-Fi down (unexpected), reconnecting");
    if (!connectSavedWifiBlocking(ctx->ssid, ctx->password, TAG, 20000)) {
      LOG_ERR(TAG, "font download: Wi-Fi not connected, abort");
      ctx->downloadFailed = true;
      return nullptr;
    }
  }

  // 作用: waitDnsReady(host, tag) -> bool —— DNS 预热, 避开"刚拿到 IP、DNS 未就绪"竞态窗口。
  //   [2026-11-11 v2 多字号] 预热主机取列表首项的 url(各字体项同主机, 预热一次即可)。
  if (ctx->items.empty() || !waitDnsReady(hostFromUrl(ctx->items.front().url), TAG)) {
    LOG_ERR(TAG, "font download: DNS not ready (items=%u)", (unsigned)ctx->items.size());
    ctx->downloadFailed = true;
    return nullptr;
  }

  // [2026-11-11 v2 多字号] 逐项下载循环。每项: buildFontPath 选根 → ensureFamilyDir →
  //   (首轮清 .part) → downloadToFileResume 断点续传 → validateCpfontFile → rename 落地。
  //   进度 = (已完成项数×100 + 当前项内百分比) / 总项数; 字节量显示当前项。
  //   落盘路径选根逻辑 [2026-11-11 修复] 不变: 既有安装根优先, 原位替换(见下方注释)。
  const size_t total = ctx->items.size();
  FontInstaller installer(sdFontSystem.registry());  // 局部实例: 只用目录操作与文件校验, 不写注册表
  for (size_t i = 0; i < total; ++i) {
    const FontUpdateCtx::Item& it = ctx->items[i];
    ctx->downloadIndex.store(static_cast<int>(i));  // [v3 UI Option B] UI 据此画"当前项"高亮

    // ── 落盘路径 [2026-11-11 修复]: 复用 FontInstaller 的选根逻辑(buildFontPath: 既有安装根优先) ──
    //   例: 家族已装在 /.fonts/NotoSansSC → 下载原位替换 /.fonts/NotoSansSC/NotoSansSC_16.cpfont;
    //   全新家族(两个根都没有) → 落默认写根(/.fonts)。filename 仍为 <title>_<size>.cpfont。
    const std::string filename = it.title + "_" + it.sizeStr + ".cpfont";
    char finalPathBuf[160];
    // 作用: FontInstaller::buildFontPath(family, filename, buf, len) —— 静态选根拼路径:
    //   findFamilyRoot(family) 命中既有安装根(/.fonts 或 /fonts)则用之, 否则 defaultWriteRoot()。
    FontInstaller::buildFontPath(it.title.c_str(), filename.c_str(), finalPathBuf, sizeof(finalPathBuf));
    const std::string finalPath(finalPathBuf);
    const std::string partPath = finalPath + ".part";  // 临时文件, 校验通过后 rename 落地

    // 作用: FontInstaller::ensureFamilyDir(family) -> bool —— 按同一选根结果逐级创建
    //   <root>/ 与 <root>/<family>/ 目录(已存在时 mkdir 返回 false 无害忽略); false=SD 写盘失败。
    if (!installer.ensureFamilyDir(it.title.c_str())) {
      LOG_ERR(TAG, "ensureFamilyDir %s failed", it.title.c_str());
      ctx->downloadFailed = true;
      ctx->downloadFileError = true;  // 建目录失败=SD 写盘问题, 走 FILE_ERROR 细分
      return nullptr;
    }
    // 首次下载清残留 .part(防"上次会话中断的旧 partial + 本次 Range 续传"错位拼接);
    //   多字号版: 首轮对【每一项】都清自己的 part; 失败重试轮 purgePart 已为 false →
    //   保留各 partial 续传(已 rename 落地的项重下时 part 不存在, 全量重下, 幂等)。
    if (ctx->purgePart) {
      // 作用: Storage.remove(path) -> bool —— 删除文件(不存在返回 false, 无害)。
      Storage.remove(partPath.c_str());
    }
    // [2026-11-11 时序调整] 旧字体删除从"下载前"移到"校验通过后、rename 前"(见下方 rename 处):
    //   失败时保留旧字体可用。成功路径仍为【全新覆盖】(对齐 System Update "每次整包重下"语义)。

    // 作用: downloadToFileResume(url, dest, progress, cancelFlag) -> DownloadError ——
    //   bounded-CHUNK 的 Range 断点续传下载: 连接断开自动重建并从磁盘 have 字节续传;
    //   progress 回调(downloaded, total)在本 worker 线程逐块触发; *cancelFlag 置位即中止(ABORTED)。
    std::atomic<int> itemPct{0};  // 当前项内百分比(同 worker 线程写, atomic 仅为与 UI 读对齐)
    auto progress = [ctx, &itemPct, i, total](size_t downloaded, size_t bytesTotal) {
      itemPct.store(bytesTotal ? static_cast<int>(downloaded * 100 / bytesTotal) : 0);
      ctx->progressPct = static_cast<int>((i * 100 + itemPct.load()) / static_cast<int>(total));
      ctx->itemProgressPct.store(itemPct.load());  // [v3 UI Option B] 当前项进度条
      // [2026-11-11 用户指令] 字节量直传 UI(进度条下文字改显"已下载 / 总大小 MB", 当前项)。
      ctx->downloadedBytes = downloaded;
      ctx->totalBytes = bytesTotal;  // 0 = 服务端未给总长 → UI 只显已下载量
    };
    const auto result = HttpDownloader::downloadToFileResume(it.url, partPath, progress, &ctx->cancel);
    if (ctx->cancel || result == HttpDownloader::DownloadError::ABORTED) {
      LOG_INF(TAG, "font download cancelled/aborted (item %u: %s)", (unsigned)i, filename.c_str());
      ctx->downloadAborted = true;
      return nullptr;
    }
    if (result != HttpDownloader::DownloadError::OK) {
      LOG_ERR(TAG, "font download failed: %s (result=%d)", it.url.c_str(), (int)result);
      ctx->downloadFailed = true;
      // FILE_ERROR = 本地落盘失败(mkdir/open 写失败, 典型: SD 未挂载); 网络类失败不置位。
      ctx->downloadFileError = (result == HttpDownloader::DownloadError::FILE_ERROR);
      return nullptr;
    }

    // 作用: validateCpfontFile(path) -> bool —— 校验 .cpfont 魔数("CPFONT\0\0" 8 字节)。
    if (!installer.validateCpfontFile(partPath.c_str())) {
      LOG_ERR(TAG, "invalid .cpfont payload: %s", partPath.c_str());
      Storage.remove(partPath.c_str());  // 内容非法, 删掉临时文件
      ctx->downloadFailed = true;
      return nullptr;
    }

    // 作用: Storage.rename(old, new) -> bool —— 同分区原子改名, .part → 最终文件。
    //   校验通过才落地, 保证字体目录里出现的 .cpfont 一定是合法文件。
    //   [2026-11-11] 落地前才删旧文件(见上方时序调整注释): 下载/校验失败不损旧字体。
    Storage.remove(finalPath.c_str());
    if (!Storage.rename(partPath.c_str(), finalPath.c_str())) {
      LOG_ERR(TAG, "rename %s -> %s failed", partPath.c_str(), finalPath.c_str());
      Storage.remove(partPath.c_str());
      ctx->downloadFailed = true;
      ctx->downloadFileError = true;
      return nullptr;
    }
    LOG_INF(TAG, "font updated (%u/%u): %s", (unsigned)(i + 1), (unsigned)total, finalPath.c_str());
    ctx->doneCount.store(static_cast<int>(i + 1));  // [v3 UI Option B] 该项状态 → "Done"
  }
  ctx->purgePart = false;  // 首轮已对全部项清过残留 part; 后续重试走断点续传
  ctx->downloadDone = true;
  LOG_INF(TAG, "all %u font file(s) updated", (unsigned)total);
  return nullptr;
}

// ===========================================================================
// UI 线程侧
// ===========================================================================

// 【作用】开始一轮"检查更新"(语言列表按 Confirm): 解析 Wi-Fi 凭据拷入 ctx; 无凭据直接切
//         FAILED 提示"请先配置 Wi-Fi"(不起 worker —— 用户指定); 有凭据则复位结论字段、
//         状态切 LOADING 并记 _prevFb 释放窗口参数(真正的 worker 提交由 loop() 完成)。
// 【入参】无。【返回值】无。
void FontUpdateActivity::startFetch() {
  // 作用: wifiRequestActive() —— 取消任何已排定的延迟关射频(keep-alive 契约, 见 WifiReconnect.h)。
  wifiRequestActive();
  if (!ctx_) ctx_ = std::make_shared<FontUpdateCtx>();
  resultAdopted_ = false;
  failIsDownload_ = false;
  failTitle_.clear();
  failHint_.clear();
  {
    std::lock_guard<std::mutex> lk(ctx_->mtx);
    ctx_->ready = false;
    ctx_->cancelled = false;
    ctx_->wifiNotConfigured = false;
    ctx_->wifiNotConnected = false;
    ctx_->fetchFailed = false;
    ctx_->items.clear();
    ctx_->purgePart = true;  // 新一轮 fetch 成功后, 下载前清一次残留 .part
    // [2026-11-11 v4 UI 方案 G] 按焦点行取语言代码传给 worker(未来多语言各自拉列表)。
    ctx_->langCode = kLangTable[selectedIndex_].code;
  }

  // 作用: WIFI_STORE.load() —— 从 NVS 重读已存 Wi-Fi 凭据(主线程安全)。
  //   凭据解析与 SystemUpdateActivity::startFetch 同款: 优先"上次连过的 SSID"
  //   (getLastConnectedSsid + findCredential), 退而取凭据列表第一个(getCredentials().front())。
  WIFI_STORE.load();
  const std::string& lastSsid = WIFI_STORE.getLastConnectedSsid();
  const WifiCredential* cred = nullptr;
  if (!lastSsid.empty()) {
    cred = WIFI_STORE.findCredential(lastSsid);
  }
  if (!cred) {
    const auto& creds = WIFI_STORE.getCredentials();
    if (!creds.empty()) cred = &creds.front();
  }
  if (cred) {
    ctx_->ssid = cred->ssid;
    ctx_->password = cred->password;
    ctx_->hasCred = true;
  } else {
    // 无已存凭据: 不起 worker, 直接提示(用户 2026-11-10 指定"没有配置 Wi-Fi 就提示")。
    ctx_->hasCred = false;
    failIsDownload_ = false;
    failTitle_ = tr(STR_CONNECT_WIFI_FIRST);  // "Please configure Wi-Fi first," / "请先配置 Wi-Fi,"
    failHint_.clear();
    state_ = State::FAILED;
    requestUpdate();
    return;
  }

  state_ = State::LOADING;
  seqAtArm_ = renderDoneSeq_.load();  // 该快照之后的下一次 render 才算"LOADING 首帧已画完"
  enterMs_ = millis();
  pendingStartFetch_ = true;          // loop() 在 _prevFb 释放窗口才提交 fetchTrampoline
  requestUpdate();                    // 先刷 "Checking..." 首帧
}

// 【作用】发起下载(fetch 命中字体后自动进入; FAILED 的 Retry 下载路径也走这里):
//         复位下载原子标记, 状态切 DOWNLOADING 并记释放窗口参数; worker 提交由 loop() 完成。
//         重试时 ctx->purgePart 已是 false → downloadTrampoline 保留 partial 断点续传。
// 【入参】无。【返回值】无。
void FontUpdateActivity::startDownload() {
  wifiRequestActive();  // 下载全程射频常开(撤销已排定的延迟关闭, 纯保险)
  ctx_->progressPct = 0;
  ctx_->itemProgressPct = 0;  // [v3 UI Option B] 逐项进度条状态复位
  ctx_->downloadIndex = -1;
  ctx_->doneCount = 0;
  ctx_->downloadedBytes = 0;   // [2026-11-11] 字节量显示从 0 起
  ctx_->totalBytes = 0;
  ctx_->downloadDone = false;
  ctx_->downloadFailed = false;
  ctx_->downloadFileError = false;
  ctx_->downloadAborted = false;
  ctx_->cancel = false;
  lastPctBucket_ = 0;  // 进度条从 0% 档起画
  failTitle_.clear();
  failHint_.clear();
  state_ = State::DOWNLOADING;
  seqAtArm_ = renderDoneSeq_.load();
  enterMs_ = millis();
  pendingStartDownload_ = true;
  requestUpdate();  // 先刷 "Downloading..." 0% 首帧
}

// 【作用】loop() 每帧调用: fetch worker 完成且未被取消时按结论切换状态 ——
//         found → startDownload(自动进入下载); wifiNotConnected/fetchFailed/无命中 → FAILED
//         并填 failTitle_/failHint_ 文案。
// 【入参】无。【返回值】bool —— true=本帧已采纳结果并切状态。
bool FontUpdateActivity::adoptFetchResult() {
  if (resultAdopted_ || !ctx_) return false;
  std::lock_guard<std::mutex> lk(ctx_->mtx);
  if (!ctx_->ready) return false;   // worker 还没完成: 本帧不做事
  if (ctx_->cancelled) {            // 界面已退出: 丢弃结果
    resultAdopted_ = true;
    return false;
  }
  resultAdopted_ = true;

  if (!ctx_->items.empty()) {
    startDownload();  // 命中字体项(全部字号) → 直接进入下载(无需再次确认, 用户指定的直通流程)
    return true;
  }
  failIsDownload_ = false;
  if (ctx_->wifiNotConnected) {
    failTitle_ = tr(STR_WIFI_CONNECT_FAILED);   // "Wi-Fi connection failed" / "Wi-Fi 连接失败"
    failHint_ = tr(STR_PLEASE_RETRY_WIFI);      // "Please retry or use another Wi-Fi."
  } else if (ctx_->fetchFailed) {
    failTitle_ = tr(STR_FETCH_FONT_LIST_FAIL);  // "Failed to fetch font list" / "无法获取字体列表"
    failHint_.clear();
  } else {
    // 接口成功但列表里没有可用 .cpfont 项: 显示"无可用字体"。
    failTitle_ = tr(STR_NO_FONTS_AVAILABLE);    // "No fonts available" / "无可用字体"
    failHint_.clear();
  }
  state_ = State::FAILED;
  requestUpdate();
  return true;
}

// ===========================================================================
// 输入循环
// ===========================================================================

void FontUpdateActivity::loop() {
  // ── _prevFb 释放窗口: "LOADING 待提交 fetch"或"DOWNLOADING 待提交 download"时 ──
  //   条件 = 该状态的首帧已实际画完(renderDoneSeq_ 越过 arm 快照) + 过了首帧延时。
  //   满足后释放 _prevFb(~52KB → TLS 握手在堆最充裕时分配), 并提交等待中的 worker。
  if ((state_ == State::LOADING && pendingStartFetch_) ||
      (state_ == State::DOWNLOADING && pendingStartDownload_)) {
    if (renderDoneSeq_.load() > seqAtArm_ && millis() - enterMs_ > kReleasePrevFbDelayMs) {
      if (display.getPrevFrameBuffer() != nullptr) {
        const size_t largestBefore = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
        // 作用: display.releasePrevFrameBuffer() —— 释放 ~52KB 差分基准帧, 给 TLS 腾连续堆。
        display.releasePrevFrameBuffer();
        if (prevFbReleased_) {
          prevFbReallocated_ = true;  // 曾释放后又被渲染重建 → onExit 需 ensure+全清恢复
        }
        LOG_INF(TAG, "released _prevFb (FontUpdate): largest %u -> %u bytes", (unsigned)largestBefore,
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
      }
      prevFbReleased_ = true;
      if (ctx_) ctx_->uiPhase.store(0);  // 网络期: _prevFb 已释放, worker 可放手握手
      // [对齐 SystemUpdateActivity 黑基差分] 首帧差分上屏后才开黑基(与 CrossPointWebServerActivity
      //   同款时机): 此后本页所有推屏走 LUT_DU_BLACKBASE 差分(~410ms), 检查中→进度→失败页的
      //   内容变化不再整屏闪; 且黑基分支不使用 _prevFb → displayBuffer 不再重建基准帧,
      //   下方 DOWNLOADING 的"渲染重建→再释放"ping-pong 自然停止, 内存窗口保持释放态。
      //   开黑基后立即重推当前画面 = 黑基建立帧静默路径(零闪, 见 FreeInkDisplay 哈希命中逻辑)。
      display.setBlackBaseMode(true);
      requestUpdate();
      if (pendingStartFetch_) {
        pendingStartFetch_ = false;
        auto* holder = new std::shared_ptr<FontUpdateCtx>(ctx_);
        // 作用: TaskWorker::instance().submit(fn) -> bool —— 提交任务到常驻 pthread;
        //   队列满返回 false(兜底置 fetchFailed, UI 显示 Retry)。
        if (!TaskWorker::instance().submit(std::bind(&FontUpdateActivity::fetchTrampoline, holder))) {
          LOG_ERR(TAG, "fetch TaskWorker submit failed");
          delete holder;
          std::lock_guard<std::mutex> lk(ctx_->mtx);
          ctx_->fetchFailed = true;
          ctx_->ready = true;
        }
      }
      if (pendingStartDownload_) {
        pendingStartDownload_ = false;
        auto* holder = new std::shared_ptr<FontUpdateCtx>(ctx_);
        if (!TaskWorker::instance().submit(std::bind(&FontUpdateActivity::downloadTrampoline, holder))) {
          LOG_ERR(TAG, "download TaskWorker submit failed");
          delete holder;
          ctx_->downloadFailed = true;
        }
      }
    }
  }
  // ── DOWNLOADING 期间维持释放窗口: 渲染(进度条)可能把 _prevFb 重建回来 → 每帧再释放 ──
  if (state_ == State::DOWNLOADING && prevFbReleased_ && display.getPrevFrameBuffer() != nullptr) {
    display.releasePrevFrameBuffer();
    prevFbReallocated_ = true;
    if (ctx_) ctx_->uiPhase.store(0);
  }

  // ── 状态机 ──
  if (state_ == State::LANG_LIST) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      finish();  // 回设置列表(startForResult 弹栈)
      return;
    }
    // [2026-11-11 v4 UI 方案 G] 上下(或左右)移动焦点行: 语言表当前仅 1 行, 移动为 no-op;
    //   未来多语言时逐行滚动焦点, 焦点行粗框指示(e-ink 窗口差分重绘)。
    if (mappedInput.wasPressed(MappedInputManager::Button::Up) ||
        mappedInput.wasPressed(MappedInputManager::Button::Left)) {
      if (selectedIndex_ > 0) {
        --selectedIndex_;
        requestUpdate();
      }
      return;
    }
    if (mappedInput.wasPressed(MappedInputManager::Button::Down) ||
        mappedInput.wasPressed(MappedInputManager::Button::Right)) {
      if (selectedIndex_ < kLangCount - 1) {
        ++selectedIndex_;
        requestUpdate();
      }
      return;
    }
    // [2026-11-11 v4 UI 方案 G] 触摸: 点中行 = 选中该行; 点已选中行 = 确认(检查更新)。
    //   行几何与 render 共用 langRowRect(), 两处永不漂移。
    int tx = 0, ty = 0;
    if (mappedInput.wasScreenTapped(tx, ty)) {
      for (int i = 0; i < kLangCount; ++i) {
        const Rect row = langRowRect(i);
        if (tx >= row.x && tx < row.x + row.width && ty >= row.y && ty < row.y + row.height) {
          if (i != selectedIndex_) {
            selectedIndex_ = i;  // 先选中, 下一次点击/Confirm 才触发检查更新
            requestUpdate();
          } else {
            startFetch();
          }
          return;
        }
      }
      return;  // 点在列表区外: 不响应(Back/Confirm 仍走按键)
    }
    if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      startFetch();
      return;
    }
    return;
  }

  if (state_ == State::LOADING) {
    // [2026-11-12 用户指令] 确认更新进入下载流程后,"字体更新(语言列表)页"视为已回收:
    //   检查更新中按 Back 直接 finish 弹栈回设置, 不回语言列表。onExit 已置
    //   cancelled/cancel → fetch worker 收尾后自动丢弃结果(TaskWorker 持 shared_ptr, 无悬空)。
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      finish();
      return;
    }
    adoptFetchResult();
    return;
  }

  if (state_ == State::DOWNLOADING) {
    // [2026-11-12 用户指令] Back = 取消下载并【直接回设置】: 置 cancel 让
    //   downloadToFileResume 尽快 ABORTED, 随即 finish() 弹栈——不再回语言列表
    //   ("字体更新页"已回收, 栈里只留设置页)。onExit 置 cancelled + ctx.reset,
    //   worker 持 shared_ptr 副本安全收尾(.part 保留, 断点续传语义不变)。
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      ctx_->cancel = true;
      finish();
      return;
    }
    if (ctx_->downloadAborted.load()) {
      // [2026-11-12 用户指令] 中止(正常路径已被上方 Back 的 finish 先行销毁, 此分支为
      //   其它中止路径的兜底) → 同样直接弹栈回设置, 不回语言列表。
      finish();
      return;
    }
    if (ctx_->downloadDone.load()) {
      // 作用: fontInstaller_.refreshRegistry() —— 重扫 SD 卡字体目录刷新全局注册表。
      //   (在 UI 线程做, 单线程写注册表; 本页即将重启, 刷新主要为兜底语义完整。)
      fontInstaller_.refreshRegistry();
      // [2026-11-11 用户指令] 下载落地后立即清字体 advance 缓存目录(/.aireader/fontadv):
      //   "文件下载好之后, 就把那个缓存的清掉" —— 确保重启后按新字体全新重建度量缓存。
      purgeFontAdvanceCache();
      // [2026-11-13 方案 A] 不再弹重启确认窗: 直接切完成页。该页仅 Confirm 键触发
      //   ESP.restart(), 重启后开机由 sdFontSystem 扫描加载新字体(缓存已清, 全新重建)。
      state_ = State::DONE;
      requestUpdate();
      return;
    }
    if (ctx_->downloadFailed.load()) {
      failIsDownload_ = true;  // Retry 走重新下载(downloadToFileResume 从 partial 续传)
      failTitle_ = tr(STR_DOWNLOAD_FAILED);  // "Download failed" / "下载失败"
      failHint_.clear();
      state_ = State::FAILED;
      requestUpdate();
      return;
    }
    // 进度 10% 一档节流: 只有跨档才重绘(e-ink 刷新贵, 档内变化不上屏)。
    const int bucket = ctx_->progressPct.load() / 10;
    if (bucket != lastPctBucket_) {
      lastPctBucket_ = bucket;
      requestUpdate();
    }
    return;
  }

  if (state_ == State::DONE) {
    // [2026-11-13 用户拍板 方案 A] 只剩一条出口: Confirm(底部提示 "Restart now") → 普通重启。
    //   Back / Left / Right / 屏幕点击一律吞掉(不返回、不重启、不重绘), 完成页不可绕过。
    if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      LOG_INF(TAG, "restart now to apply font (DONE page, single key)");
      ESP.restart();
    }
    return;
  }

  if (state_ == State::FAILED) {
    // [2026-11-12 用户指令] 下载流程一旦进入, 语言列表页即"已回收": 失败页 Back 也直接
    //   finish 回设置(不再回语言列表); Retry 语义不变(仍留在本页按 Confirm 重试)。
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      finish();
      return;
    }
    if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      if (failIsDownload_) {
        startDownload();  // 下载失败重试: partial 在 SD 上, downloadToFileResume 断点续传
      } else {
        startFetch();  // 查询失败重试: 重新走 Wi-Fi + 接口
      }
      return;
    }
    return;
  }
}

// ===========================================================================
// 渲染
// ===========================================================================

// 【作用】语言列表行几何(v4 UI 方案 G, 2026-11-11 用户拍板): render 画行与 loop 触摸命中
//         判定共用同一份计算(两处坐标永不漂移), 见 .h langRowRect() 注释。
// 【入参】index —— 语言表 0-based 行号。【返回值】Rect —— 该行区域(逐行向下排)。
Rect FontUpdateActivity::langRowRect(int index) const {
  const auto metrics = UITheme::getInstance().getMetrics();
  const int listTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing + kLangListTopGap;
  return Rect{metrics.contentSidePadding,
              listTop + index * (kLangRowHeight + kLangRowGap),
              static_cast<int>(renderer.getScreenWidth()) - metrics.contentSidePadding * 2,
              kLangRowHeight};
}

void FontUpdateActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  renderer.clearScreen();

  // 作用: GUI.drawHeader(renderer, rect, title) —— 画页面顶栏(标题居中)。
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                 tr(STR_FONT_UPDATE));

  const auto lineHeight = renderer.getLineHeight(UI_12_FONT_ID);
  // [2026-11-11 v4 UI] 原 contentTop/单卡片几何已随方案 G 行列表重构移除; 行几何由
  //   langRowRect(index) 统一计算(render 与 loop 触摸命中共用)。
  const auto centerY = (pageHeight - lineHeight) / 2;

  if (state_ == State::LANG_LIST) {
    // [2026-11-11 v4 UI 方案 G, 用户拍板] 语言列表 → 上下竖排圆角卡片行, 行内左右结构:
    //   左 = 语言名(语言自身文字, 不翻译; UI_12 绘制, CJK 字符经 renderer fallbackFontMap
    //        自动走 14pt CJK 字体 —— 同 PhoneTransferActivity 文案的 fallback 行为);
    //   右 = 该语言的字体描述(接口 des 字段, 未 fetch 时回落 STR_FONT_OFFICIAL)。
    //   选中行粗框 + 行尾 '>' 箭头; 点行选中、再点/Confirm = 检查更新; Back = 回设置列表。
    //   行数据来自 kLangTable —— 未来多语言在表尾追加即可, 列表上下排不占满。
    const int rowLineH = renderer.getLineHeight(UI_12_FONT_ID);
    const int cjkLineH = renderer.getLineHeight(NOTOSANSSC_UI_14_FONT_ID);
    // 名称行高按"实际绘制字体"取: 首字节 >=0x80 说明含多字节 UTF-8(CJK fallback 14pt)。
    auto nameLineHeight = [&](const char* name) -> int {
      return (static_cast<unsigned char>(name[0]) >= 0x80) ? cjkLineH : rowLineH;
    };
    for (int i = 0; i < kLangCount; ++i) {
      const Rect row = langRowRect(i);
      const bool focused = (i == selectedIndex_);
      // 作用: renderer.drawRoundedRect(x, y, w, h, lineWidth, cornerRadius, state) ——
      //       圆角矩形外框; 选中行 2px 粗框, 未选中行 1px 细框。
      renderer.drawRoundedRect(row.x, row.y, row.width, row.height,
                               /*lineWidth=*/focused ? 2 : 1, /*cornerRadius=*/8, /*state=*/true);
      constexpr int kRowInnerPad = 20;   // [v5 用户反馈] 行内左右内边距 14 → 20
      // 左侧: 语言名(按实际绘制字体行高在行内垂直居中; CJK fallback 14pt 行盒 42px)。
      const char* langName = kLangTable[i].name;
      const int nameY = row.y + (row.height - nameLineHeight(langName)) / 2;
      renderer.drawText(UI_12_FONT_ID, row.x + kRowInnerPad, nameY, langName, true);
      // 右侧: 描述(选中行追加 " >" 箭头)拼成一条字符串一次绘制, 右对齐。
      //   [v6 修复"官方字体偏低"] 根因: "官方字体" 是 CJK → 实际绘制走 14pt fallback
      //   (行盒 42px), v5 却按 UI_12 拉丁行高居中 → 行盒顶下移 ~13px, 字身整体偏低。
      //   现与左侧语言名用同一套"实际字体行高"居中(nameLineHeight), 行盒顶/基线完全一致;
      //   箭头并入同一字符串同次绘制, 与描述天然对齐(不再有独立定位的箭头)。
      const char* desText = (ctx_ && !ctx_->items.empty() && !ctx_->items.front().des.empty())
                                ? ctx_->items.front().des.c_str()
                                : tr(STR_FONT_OFFICIAL);
      std::string rightText(desText);
      if (focused) rightText += " >";
      const int rightY = row.y + (row.height - nameLineHeight(rightText.c_str())) / 2;
      const int rightW = renderer.getTextWidth(UI_12_FONT_ID, rightText.c_str());
      renderer.drawText(UI_12_FONT_ID, row.x + row.width - kRowInnerPad - rightW,
                        rightY, rightText.c_str(), true);
    }
    // 列表下方操作提示(常规字重, 视觉弱化): 末行底边 + 24px。
    const Rect lastRow = langRowRect(kLangCount - 1);
    renderer.drawCenteredText(UI_12_FONT_ID, lastRow.y + lastRow.height + 24,
                              tr(STR_FONT_CHECK_HINT));
    // 作用: mappedInput.mapLabels(b1,b2,b3,b4) —— 把按键提示文本映射为 4 个按钮位文案。
    // [2026-11-11 v4 UI 方案 G] 语言表当前仅 1 行, 上/下移焦点提示无意义 → 传空串隐藏
    //   (drawButtonHints 对空标签不绘制); 若未来语言多于一行, 恢复传上下键提示文案。
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  } else if (state_ == State::LOADING) {
    renderer.drawCenteredText(UI_12_FONT_ID, centerY, tr(STR_CHECKING_UPDATE));
  } else if (state_ == State::DOWNLOADING) {
    // [2026-11-11 v4 用户反馈修版] Option B 列表四项观感修正:
    //   ① 整体上移——"正在下载…"/家族名/列表锚定 header 正下方(不再垂直居中压在下半屏);
    //   ② 列表左右外边距加大(每侧 contentSidePadding+16 = 36px, 不再几乎顶到屏幕边);
    //   ③ 卡片圆角 6→12(更圆润);
    //   ④ 卡内边距加大(文本距卡边 20px 横 / 16px 纵, 行高随之加大)。
    //   逐项状态渲染不变: Done / 当前项(BOLD 名 + 行右端 NN% + 卡内进度条) / Queued。
    // [2026-11-11 v5 用户反馈"正在下载和下面文字叠在一起"] 根因: "正在下载…" 含 CJK →
    //   实际绘制走 14pt fallback(行盒 42px), 而家族名/列表起点却按 UI_12 拉丁行高
    //   (lineHeight≈16px)排 → 家族名画进标题字身里。修复: 标题行高按"实际绘制字体"取
    //   (首字节 >=0x80 判定), 家族名/列表起点用该行高推进; 与 header 间距 6 → 12。
    const int headerBottom = metrics.topPadding + metrics.headerHeight;
    const char* dlTitle = tr(STR_DOWNLOADING);
    const int dlTitleLineH = (static_cast<unsigned char>(dlTitle[0]) >= 0x80)
                                 ? renderer.getLineHeight(NOTOSANSSC_UI_14_FONT_ID)
                                 : lineHeight;
    const int dlTitleY = headerBottom + 12;
    renderer.drawCenteredText(UI_12_FONT_ID, dlTitleY, dlTitle);
    int nextY = dlTitleY + dlTitleLineH;  // 家族名/列表从"标题行盒底"起排(原 lineHeight 导致上叠)
    if (ctx_ && !ctx_->items.empty()) {
      renderer.drawCenteredText(UI_12_FONT_ID, nextY,
                                ctx_->items.front().title.c_str(), true, EpdFontFamily::BOLD);
      nextY += lineHeight;
    }
    const int listX = metrics.contentSidePadding + 16;
    const int listW = static_cast<int>(pageWidth) - listX * 2;
    const int doneCount = ctx_ ? ctx_->doneCount.load() : 0;
    const int activeIdx = ctx_ ? ctx_->downloadIndex.load() : -1;
    // [2026-11-11 v5 用户反馈] 标题/家族名与下方进度条列表的间距太窄: 16 → 26(+10)。
    int rowY = nextY + 26;
    for (size_t i = 0; ctx_ && i < ctx_->items.size(); ++i) {
      const bool isActive = (static_cast<int>(i) == activeIdx);
      const bool isDone = (static_cast<int>(i) < doneCount);
      // 卡高: 当前项 = 名行 + 进度条 + 上下留白; 其余 = 名行 + 上下留白(16px 纵向内边距)。
      const int rowH = isActive ? lineHeight + metrics.progressBarHeight + 44 : lineHeight + 32;
      // 作用: renderer.drawRoundedRect(x, y, w, h, lineWidth, cornerRadius, state) —— 项卡片外框。
      renderer.drawRoundedRect(listX, rowY, listW, rowH, /*lineWidth=*/1, /*cornerRadius=*/12, true);
      // 行左端: 字号名(title + size, 如 "NotoSansSC 16"); 当前项加粗。距卡左/上边 20/16px。
      const std::string rowName = ctx_->items[i].title + " " + ctx_->items[i].sizeStr;
      renderer.drawText(UI_12_FONT_ID, listX + 20, rowY + 16, rowName.c_str(), /*black=*/true,
                        isActive ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
      // 行右端状态文字: 右对齐(getTextWidth 反推 x), 距卡右边 20px。
      if (isActive) {
        // 当前项百分比: 档位化(与 loop() 10% 节流同步, 重绘帧之间条值不跳变)。
        const int pctBucket = (ctx_->itemProgressPct.load() / 10) * 10;
        char pctText[8];
        snprintf(pctText, sizeof(pctText), "%d%%", pctBucket);
        const int pctW = renderer.getTextWidth(UI_12_FONT_ID, pctText);
        renderer.drawText(UI_12_FONT_ID, listX + listW - 20 - pctW, rowY + 16, pctText);
        // 作用: GUI.drawProgressBar(renderer, rect, current, total, showPercent) —— 进度条外框+填充;
        //   showPercent=false(BaseTheme 自带的"条下居中百分比"不画, 百分比已在行右端)。
        GUI.drawProgressBar(renderer,
                            Rect{listX + 20, rowY + lineHeight + 18, listW - 40,
                                 metrics.progressBarHeight},
                            static_cast<size_t>(pctBucket), 100, /*showPercent=*/false);
      } else {
        const char* statusText = isDone ? "Done" : "Queued";  // e-ink 黑白: 用文字区分, 无灰阶
        const int stW = renderer.getTextWidth(UI_12_FONT_ID, statusText);
        renderer.drawText(UI_12_FONT_ID, listX + listW - 20 - stW, rowY + 16, statusText);
      }
      rowY += rowH + 12;  // 项间距 12px
    }
    // 下载量文字(当前项): bytes → MB×10 整数运算(1024*1024/10), 拆整数/一位小数, 浮点 printf 规避。
    char sizeText[32];
    const uint64_t dlBytes = ctx_ ? ctx_->downloadedBytes.load() : 0;
    const uint64_t totBytes = ctx_ ? ctx_->totalBytes.load() : 0;
    const uint64_t dlMbX10 = dlBytes * 10 / (1024 * 1024);
    if (totBytes > 0) {
      const uint64_t totMbX10 = totBytes * 10 / (1024 * 1024);
      snprintf(sizeText, sizeof(sizeText), "%u.%u / %u.%u MB", (unsigned)(dlMbX10 / 10),
               (unsigned)(dlMbX10 % 10), (unsigned)(totMbX10 / 10), (unsigned)(totMbX10 % 10));
    } else {
      snprintf(sizeText, sizeof(sizeText), "%u.%u MB", (unsigned)(dlMbX10 / 10),
               (unsigned)(dlMbX10 % 10));
    }
    renderer.drawCenteredText(UI_12_FONT_ID, rowY + 8, sizeText, true, EpdFontFamily::BOLD);
    const auto labels = mappedInput.mapLabels(tr(STR_CANCEL), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  } else if (state_ == State::DONE) {
    // [2026-11-13 用户拍板 方案 A] 完成页不再弹 OptionPopup: 对勾圆圈图标 + "Font installed!"
    //   居中, 重启提示文字移到本 Activity 页面下方(按键提示条之上), 底部只留一个 Restart 提示。
    const int iconR = 24;
    const int iconCy = static_cast<int>(centerY) - lineHeight * 2 - iconR;
    renderer.drawArc(iconR, pageWidth / 2, iconCy, 1, 1, 2, true);
    renderer.drawArc(iconR, pageWidth / 2, iconCy, -1, 1, 2, true);
    renderer.drawArc(iconR, pageWidth / 2, iconCy, 1, -1, 2, true);
    renderer.drawArc(iconR, pageWidth / 2, iconCy, -1, -1, 2, true);
    renderer.drawLine(pageWidth / 2 - 11, iconCy + 1, pageWidth / 2 - 3, iconCy + 9, 2, true);
    renderer.drawLine(pageWidth / 2 - 3, iconCy + 9, pageWidth / 2 + 13, iconCy - 9, 2, true);
    renderer.drawCenteredText(UI_12_FONT_ID, centerY, tr(STR_FONT_INSTALLED), true,
                              EpdFontFamily::BOLD);
    // 作用: renderer.drawCenteredText(fontId, y, text, ...) —— 按屏宽居中画一行文字(y = 文本顶)。
    //   位置取屏高 3/4: 落在页面下部、底部按键提示带(metrics.buttonHintsHeight)之上, 不与之重叠。
    //   [2026-11-13 用户指令] 字体名(NotoSansSC)副行已删除。
    const int promptY = static_cast<int>(pageHeight) * 3 / 4;
    renderer.drawCenteredText(UI_12_FONT_ID, promptY, tr(STR_FONT_RESTART_PROMPT));
    // 作用: mappedInput.mapLabels(back, confirm, previous, next) —— 按硬件位序把 4 个语义标签
    //   排到提示条固定位置; drawButtonHints 对空串不绘制(LyraTheme.cpp:699)。只给 confirm 非空,
    //   于是只剩一个 "Restart now", Back / Left / Right 三个标签全部消失(用户 2026-11-13 指令)。
    const auto labels = mappedInput.mapLabels("", tr(STR_RESTART_NOW), "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  } else if (state_ == State::FAILED) {
    renderer.drawCenteredText(UI_12_FONT_ID, centerY - lineHeight, failTitle_.c_str(), true,
                              EpdFontFamily::BOLD);
    if (!failHint_.empty()) {
      renderer.drawCenteredText(UI_12_FONT_ID, centerY + metrics.verticalSpacing, failHint_.c_str());
    }
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_RETRY), "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }

  // 作用: renderer.displayBuffer() —— 把帧缓冲推给显示任务(差分刷新)。
  renderer.displayBuffer();
  renderDoneSeq_.fetch_add(1);  // loop() 据此判定"最近一次绘制请求已实际完成"(释放窗口条件)
}
