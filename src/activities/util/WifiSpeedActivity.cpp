#include "WifiSpeedActivity.h"

// 本文件仅 -DLOG_WRITE_SDCARD=1 诊断构建参与编译, 其它 env 整体编译为空(见头文件说明)。
#if defined(LOG_WRITE_SDCARD) && LOG_WRITE_SDCARD

// =====================================================================================
// 本文件引入的头文件及其提供的【宏 / 类型 / 函数】清单:
//   <GfxRenderer.h>     → GfxRenderer 类(renderer 成员): clearScreen/drawCenteredText/
//                         getScreenWidth/getScreenHeight/displayBuffer
//   <Logging.h>         → LOG_DBG/LOG_INF/LOG_ERR(串口日志, 诊断构建下同步落 SD 卡日志流)
//   <HalDisplay.h>      → 全局 display 对象: setBaselessMode(bool)(释放/重建 52KB _prevFb 差分
//                         基准)、HalDisplay::FAST_REFRESH(推屏模式枚举)
//   <HalStorage.h>      → Storage 单例: exists/remove/openFileForWrite(tag,path,HalFile&);
//                         HalFile: isOpen/write(const void*,size_t)->size_t/close
//   <WiFi.h>            → WiFi.status()/localIP()/getMode()/mode()(射频状态与开关)
//   <esp_heap_caps.h>   → heap_caps_get_free_size/get_largest_free_block(MALLOC_CAP_8BIT)(堆水位)
//   "components/UITheme.h" → 全局 GUI: drawButtonHints(renderer, btn1..btn4)(底部按键提示)
//   "fontIds.h"         → NOTOSANS_14_FONT_ID / UI_12_FONT_ID(标题/正文字号枚举)
//   "MappedInputManager.h" → mappedInput: wasPressed(Button::Back); mapLabels(...)
//   "network/TaskWorker.h"     → TaskWorker::instance().submit(std::function<void()>)(常驻后台线程)
//   "network/HttpDownloader.h" → HttpDownloader::downloadToFileResume(url,dest,progress,cancel,
//                         user,pass,expectedTotal)->DownloadError; closeCachedConnections()
//   "network/WifiReconnect.h"  → wifiRequestActive()(取消延迟关射频排定);
//                         connectSavedWifiBlocking(ssid,password,tag,timeoutMs)->bool(阻塞连网)
//   "WifiCredentialStore.h"    → WIFI_STORE 宏(load/getLastConnectedSsid/findCredential/
//                         getCredentials); WifiCredential{ssid,password}
// =====================================================================================

#include <cstdio>   // snprintf: 拼速度采样行/汇总行(整数 KB/s, 不用 %f 规避 newlib nano 浮点格式化)
#include <functional>  // std::bind: 把 worker 入口提交给 TaskWorker(与 CloudBookDownloadActivity 同款)

#include <WiFi.h>
#include <esp_heap_caps.h>

#include <GfxRenderer.h>
#include <Logging.h>
#include <HalDisplay.h>
#include <HalStorage.h>

#include "components/UITheme.h"
#include "fontIds.h"
#include "MappedInputManager.h"
#include "network/TaskWorker.h"
#include "network/HttpDownloader.h"
#include "network/WifiReconnect.h"
#include "WifiCredentialStore.h"

static const char* const TAG = "WSPD";

// 默认测速 URL(CMD:WSPD 后跟 URL 可覆盖)。
static constexpr const char* kDefaultUrl =
    // "https://cn.ai-reader.com.cn/upload/file/IMG_20180101_000113.jpg";
    "https://static.ai-reader.com.cn/19791795231535.png";
// 落盘目标(SD 根目录): 每轮下载前删除 -> 保证每次都是全量测速(见头文件"与 416 短路"说明)。
static constexpr const char* kDestPath = "/wspd_test.jpg";
// 整场采样+汇总的落盘路径(每次测速覆盖写, 诊断用)。
static constexpr const char* kLogPath = "/wspd_log.log";
// 串口采样间隔(ms): 与 CloudBookDownload 的逐回调进度不同, 这里按时间采样避免高频刷 log 拖慢下载。
static constexpr unsigned long kSampleMs = 500;
// 采样行上限(防异常超长下载把 RAM 吃爆: 每行 ~64B, 600 行 ≈ 38KB 上限; 超出后停止采样
// 但继续下载, 串口日志照打, 汇总不受影响)。
static constexpr size_t kMaxSamples = 600;

// worker/UI 共享上下文(头文件前置声明, 此处定义; 置于匿名命名空间【外】的文件作用域 ——
// 匿名空间里定义外链类的成员类会踩 internal-linkage 违例, 文件作用域最稳)。
struct WifiSpeedActivity::SpeedState {
  std::string url;              // 本轮 URL
  std::string dest = kDestPath; // 落盘目标
  // 主线程(onEnter)解析好的 Wi-Fi 凭据(NVS 读取必须主线程做, worker 只读 —— 与
  // CloudBookDownloadActivity DlState.ssid/password 同一铁律, 避免后台线程碰持久化存储)。
  std::string ssid;
  std::string password;
  bool hasCred = false;
  // 进度/状态(worker 写 / render+loop 读, atomic 无锁)。
  std::atomic<int> phase{0};            // 0=idle 1=connecting 2=downloading 3=done 4=failed
  std::atomic<size_t> downloaded{0};    // 已下载字节
  std::atomic<size_t> total{0};         // 总字节(Content-Length, 未知为 0)
  std::atomic<int> result{-1};          // HttpDownloader::DownloadError(完成/失败后有效)
  bool cancel = false;                  // onExit 置位 -> downloadToFileResume 轮询中止
  // 注: 与 CloudBookDownloadActivity::DlState::cancel 同款【普通 bool】—— downloadToFileResume
  //     第 4 参签名是 bool*(非 atomic), 且写读模式相同(仅主线程 onExit/loop 写, worker 读)。
  std::atomic<bool> finished{false};    // worker 整体结束(成功/失败/取消)
  std::atomic<uint32_t> startMs{0};     // 下载开始时刻(millis; render 算 avg 用, atomic 防撕裂)
  std::atomic<uint32_t> endMs{0};       // 下载结束时刻(millis)
  // 采样(worker 线程独占, 无锁)。
  uint32_t lastSampleMs = 0;            // 上次采样时刻
  size_t lastSampleBytes = 0;           // 上次采样已下载字节
  std::vector<std::string> samples;     // 采样行(结束时随汇总一次性落盘, 下载期间不碰 SD 不拖速度)
};

namespace {

// 【作用】把字节数格式化成 "xxx.xKB"/"x.xMB" 字符串(整数运算, 不用 %f)。
// 【入参】bytes — 字节数。【返回值】std::string — 形如 "1314.6KB"。
std::string fmtBytes(size_t bytes) {
  char buf[32];
  if (bytes >= 1024u * 1024u) {
    const uint32_t whole = static_cast<uint32_t>(bytes / (1024u * 1024u));
    const uint32_t frac = static_cast<uint32_t>((bytes % (1024u * 1024u)) * 10u / (1024u * 1024u));
    snprintf(buf, sizeof(buf), "%u.%uMB", whole, frac);
  } else {
    const uint32_t whole = static_cast<uint32_t>(bytes / 1024u);
    const uint32_t frac = static_cast<uint32_t>((bytes % 1024u) * 10u / 1024u);
    snprintf(buf, sizeof(buf), "%u.%uKB", whole, frac);
  }
  return buf;
}

// 【作用】把速度格式化成 "xxx.xKB/s"(单位: 字节/毫秒 -> KB/s, 整数十分位, 不用 %f)。
// 【入参】bytes — 该时段字节数; ms — 该时段毫秒数(ms==0 时返回 "0.0KB/s")。
// 【返回值】std::string — 形如 "96.3KB/s"。
std::string fmtSpeed(size_t bytes, unsigned long ms) {
  if (ms == 0) return "0.0KB/s";
  // KB/s = bytes / (ms/1000) / 1024 = bytes * 1000 / ms / 1024; 十分位: ×10。
  const uint64_t tenths = static_cast<uint64_t>(bytes) * 10000u / ms / 1024u;
  char buf[32];
  snprintf(buf, sizeof(buf), "%u.%uKB/s",
           static_cast<unsigned>(tenths / 10u), static_cast<unsigned>(tenths % 10u));
  return buf;
}

}  // namespace

// =====================================================================================
// 生命周期
// =====================================================================================

WifiSpeedActivity::WifiSpeedActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                     std::string url)
    : Activity("WifiSpeed", renderer, mappedInput),
      st_(std::make_shared<SpeedState>()),
      url_(url.empty() ? kDefaultUrl : std::move(url)) {
  st_->url = url_;
}

// 【作用】进入测速页(主线程): 解析 Wi-Fi 凭据(NVS 读取必须主线程) -> 释放 _prevFb 进 baseless
//         模式(给 TLS 握手/下载缓冲腾 52KB 连续堆, 与 CloudBookDownload 的 _prevFb 释放同目的,
//         但用整会话 baseless 一次到位, 免掉逐项全刷的释放/重建协调) -> 刷首帧 -> 起 worker。
// 【入参】无。【返回值】无。
void WifiSpeedActivity::onEnter() {
  Activity::onEnter();

  // 作用: WIFI_STORE.load() —— 从 NVS 载入已存 Wi-Fi 凭据到内存单例(主线程, 与
  //       CloudBookDownloadActivity::onEnter:612 同款; 后台线程读 NVS 会撞持久化存储)。
  WIFI_STORE.load();
  const std::string& lastSsid = WIFI_STORE.getLastConnectedSsid();
  const WifiCredential* cred = nullptr;
  if (!lastSsid.empty()) {
    cred = WIFI_STORE.findCredential(lastSsid);  // 优先用"上次连过的 SSID"
  }
  if (!cred) {
    const auto& all = WIFI_STORE.getCredentials();
    if (!all.empty()) cred = &all.front();       // 退而取凭据列表第一个
  }
  if (cred) {
    st_->ssid = cred->ssid;
    st_->password = cred->password;
    st_->hasCred = true;
    LOG_INF(TAG, "cred resolved ssid=%s", cred->ssid.c_str());
  }

  // 作用: display.setBaselessMode(true) —— 释放 52KB _prevFb 差分基准 + 置 baseless 标志;
  //       整个测速会话无差分快刷(每次重绘全刷), onExit setBaselessMode(false) 恢复。
  display.setBaselessMode(true);

  requestUpdate();   // 首帧(标题 + Connecting...), worker 起线程后先连网, 不与首帧渲染抢堆
  spawnWorker();
}

// 【作用】离开测速页: 置 cancel 让 downloadToFileResume 轮询尽快中止(worker 持 shared_ptr 自清,
//         不引用 this); 退出 baseless 模式(下一界面首帧 ensurePrevFrameBuffer 重建 _prevFb)。
// 【入参】无。【返回值】无。
void WifiSpeedActivity::onExit() {
  if (st_) st_->cancel = true;
  Activity::onExit();
  // 作用: display.setBaselessMode(false) —— 退出无基准模式(清标志); _prevFb 由下一界面首帧
  //       ensurePrevFrameBuffer() 幂等重建, 失败则走既有静默重启整理堆的兜底(与 EPUB 阅读器同路径)。
  display.setBaselessMode(false);
}

// 【作用】每帧轮询: Back 退出; phase 变档或进度跨 10% 台阶才 requestUpdate(baseless 全刷节流)。
// 【入参】无。【返回值】无。
void WifiSpeedActivity::loop() {
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    if (st_) st_->cancel = true;
    finish();
    return;
  }
  if (!st_) return;

  const int phase = st_->phase.load();
  int pct10 = -1;
  if (phase == 2) {
    const size_t total = st_->total.load();
    if (total > 0) {
      pct10 = static_cast<int>((st_->downloaded.load() * 100u / total) / 10u);  // 0~10
    }
  }
  if (phase != lastDrawnPhase_ || pct10 != lastDrawnPct10_) {
    lastDrawnPhase_ = phase;
    lastDrawnPct10_ = pct10;
    requestUpdate();
  }
}

// 【作用】下载进行中(未 finished)保持 CPU 全速, 与传输类 Activity 对齐。
// 【入参】无。【返回值】bool — true=禁自动降频/休眠。
bool WifiSpeedActivity::preventAutoSleep() {
  return st_ && !st_->finished.load();
}

// =====================================================================================
// 渲染(最小 UI: 标题 + URL + 状态/进度/速度 + Back 提示)
// =====================================================================================

// 【作用】绘制整页状态。baseless 模式下由驱动侧统一走全刷(白刷/周期黑刷), 本函数只管画帧。
// 【入参】RenderLock&& — 渲染互斥锁。【返回值】无。
void WifiSpeedActivity::render(RenderLock&&) {
  renderer.clearScreen();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  (void)pageWidth;

  renderer.drawCenteredText(NOTOSANS_14_FONT_ID, 40, "WiFi Speed Test");

  // URL 太长一行放不下: 只画主机名之后 36 字符(文件名段足够定位)。
  std::string urlLine = st_ ? st_->url : std::string();
  if (urlLine.size() > 40) urlLine = urlLine.substr(urlLine.size() - 40);
  renderer.drawCenteredText(UI_12_FONT_ID, 100, urlLine.c_str());

  if (!st_) {
    renderer.drawCenteredText(UI_12_FONT_ID, pageHeight / 2, "no state");
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    return;
  }

  const int phase = st_->phase.load();
  char line[128];
  int y = pageHeight / 2 - 60;
  switch (phase) {
    case 0:
    case 1:
      renderer.drawCenteredText(UI_12_FONT_ID, y, "Connecting Wi-Fi...");
      break;
    case 2: {
      const size_t dl = st_->downloaded.load();
      const size_t total = st_->total.load();
      const uint32_t elapsed = millis() - st_->startMs.load();
      if (total > 0) {
        snprintf(line, sizeof(line), "%d%%  %s / %s", static_cast<int>(dl * 100u / total),
                 fmtBytes(dl).c_str(), fmtBytes(total).c_str());
      } else {
        snprintf(line, sizeof(line), "%s / ?", fmtBytes(dl).c_str());
      }
      renderer.drawCenteredText(NOTOSANS_14_FONT_ID, y, line);
      renderer.drawCenteredText(UI_12_FONT_ID, y + 70,
                                ("avg " + fmtSpeed(dl, elapsed)).c_str());
      break;
    }
    case 3: {
      const uint32_t elapsed = st_->endMs.load() - st_->startMs.load();
      snprintf(line, sizeof(line), "Done  %s  %lu.%lus", fmtBytes(st_->downloaded.load()).c_str(),
               static_cast<unsigned long>(elapsed / 1000u),
               static_cast<unsigned long>((elapsed % 1000u) / 100u));
      renderer.drawCenteredText(NOTOSANS_14_FONT_ID, y, line);
      renderer.drawCenteredText(UI_12_FONT_ID, y + 70,
                                ("avg " + fmtSpeed(st_->downloaded.load(), elapsed)).c_str());
      renderer.drawCenteredText(UI_12_FONT_ID, y + 130, "log: /wspd_log.log");
      break;
    }
    default: {
      if (st_->result.load() == -2) {  // -2: worker 内置"连不上 Wi-Fi"标记(见 workerEntry)
        renderer.drawCenteredText(NOTOSANS_14_FONT_ID, y, "Failed: Wi-Fi connect");
      } else {
        snprintf(line, sizeof(line), "Failed: download result=%d", st_->result.load());
        renderer.drawCenteredText(NOTOSANS_14_FONT_ID, y, line);
      }
      renderer.drawCenteredText(UI_12_FONT_ID, y + 130, "log: /wspd_log.log");
      break;
    }
  }

  // 底部按键提示: 仅 Back(退出测速页)。
  const auto labels = mappedInput.mapLabels("Back", "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

// =====================================================================================
// worker(TaskWorker 常驻线程, 与 CloudBookDownloadActivity::spawnWorker/downloadThreadEntry 同构)
// =====================================================================================

// 【作用】把共享上下文提交到 TaskWorker(队列满则放弃并置失败态)。
// 【入参】无。【返回值】无。
void WifiSpeedActivity::spawnWorker() {
  auto* holder = new std::shared_ptr<SpeedState>(st_);  // 堆上, worker 接管(Activity 销毁不悬空)
  // 作用: TaskWorker::submit(fn) —— 提交到开机常驻后台线程(16KB 栈, TLS/网络任务专用),
  //       队列满返回 false; 失败则回收 holder 并标记失败态。
  if (!TaskWorker::instance().submit(std::bind(&WifiSpeedActivity::workerEntry, holder))) {
    LOG_ERR(TAG, "TaskWorker submit failed");
    st_->phase.store(4);
    st_->result.store(-3);  // -3: 未跑起来(提交失败), 与下载错误码区分
    st_->finished.store(true);
    delete holder;
    return;
  }
}

// 【作用】测速主流程(与 CloudBookDownloadActivity::downloadThreadEntry 同一链路):
//   ① wifiRequestActive 撤销延迟关射频 -> ② 按需阻塞连网(connectSavedWifiBlocking) ->
//   ③ closeCachedConnections 腾堆 -> ④ 删除旧目标文件(强制全量测速) -> ⑤ downloadToFileResume
//   全量下载(每 500ms 一行 [WSPD] 采样进串口) -> ⑥ 汇总(字节/耗时/均速)落盘 /wspd_log.log ->
//   ⑦ 关连接池 + 关射频。
// 【入参】arg — std::shared_ptr<SpeedState>*（堆上）。
// 【返回值】nullptr。
void* WifiSpeedActivity::workerEntry(void* arg) {
  std::unique_ptr<std::shared_ptr<SpeedState>> holder(
      reinterpret_cast<std::shared_ptr<SpeedState>*>(arg));
  std::shared_ptr<SpeedState> s = std::move(*holder);

  // ① 射频所有权: 撤销此前界面排定的延迟关射频(与 downloadThreadEntry:782 同款)。
  // 作用: wifiRequestActive() —— 清零待关闭计时, 测速期间射频保持开启。
  wifiRequestActive();

  // ② 按需联网: 已连上直接复用; 未连上凭主线程解析好的凭据阻塞连接(20s 超时)。
  //    凭据读取(NVS)已在 onEnter 主线程完成, worker 只读内存拷贝, 不碰持久化存储。
  s->phase.store(1);
  if (!(WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0))) {
    if (!s->hasCred ||
        !connectSavedWifiBlocking(s->ssid, s->password, TAG, 20000)) {
      LOG_ERR(TAG, "cannot connect WiFi, abort");
      s->result.store(-2);  // 连不上 Wi-Fi(与下载错误码区分)
      s->phase.store(4);
      s->finished.store(true);
      if (WiFi.getMode() != WIFI_OFF) WiFi.mode(WIFI_OFF);
      return nullptr;
    }
  }
  LOG_INF(TAG, "WiFi ok ssid=%s ip=%s", s->ssid.c_str(), WiFi.localIP().toString().c_str());

  // ③ 关掉连接池里的空闲 keep-alive TLS 连接(~13KB/条), 给本次下载的 TLS 握手腾 largest
  //    (与 downloadThreadEntry:889 同款; 无 PSRAM 板握手吃 largest, 不腾会 -112/-342)。
  // 作用: HttpDownloader::closeCachedConnections() —— 关闭并清空 keep-alive 连接池。
  HttpDownloader::closeCachedConnections();

  // ④ 删除旧目标文件: 该主机对图片 URL 忽略 Range(回 200 整包), 残留文件会让 downloadToFileResume
  //    的 416 分支直接短路 OK, 第二轮测速就变成"0 字节秒完成"污染数据 —— 每轮强制从头。
  if (Storage.exists(s->dest.c_str())) {
    // 作用: Storage.remove(path) —— 删除 SD 卡文件(不存在时静默返回)。
    Storage.remove(s->dest.c_str());
    LOG_INF(TAG, "removed stale %s", s->dest.c_str());
  }

  // ⑤ 全量下载(进度回调只更新 atomic + 每 500ms 打一行采样, 期间不碰 SD 不拖速度)。
  const size_t largestBefore = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  s->startMs.store(millis());
  s->phase.store(2);
  LOG_INF(TAG, "download start url=%s dest=%s free=%u largest=%u", s->url.c_str(),
          s->dest.c_str(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
          (unsigned)largestBefore);

  auto progress = [s](size_t downloaded, size_t total) {
    s->downloaded.store(downloaded);
    s->total.store(total);
    if (s->lastSampleMs == 0) {  // 首个采样点只记基准, 不出速率
      s->lastSampleMs = millis();
      s->lastSampleBytes = downloaded;
      return;
    }
    const uint32_t now = millis();
    if (now - s->lastSampleMs < kSampleMs) return;
    const uint32_t dt = now - s->lastSampleMs;
    const size_t db = downloaded >= s->lastSampleBytes ? downloaded - s->lastSampleBytes : 0;
    const uint32_t elapsedTotal = now - s->startMs.load();
    char line[128];
    const int pct = total ? static_cast<int>(downloaded * 100u / total) : -1;
    snprintf(line, sizeof(line), "%s/%s %d%% inst=%s avg=%s", fmtBytes(downloaded).c_str(),
             total ? fmtBytes(total).c_str() : "?", pct, fmtSpeed(db, dt).c_str(),
             fmtSpeed(downloaded, elapsedTotal).c_str());
    LOG_INF(TAG, "%s", line);
    if (s->samples.size() < kMaxSamples) s->samples.push_back(line);
    s->lastSampleMs = now;
    s->lastSampleBytes = downloaded;
  };

  // 作用: HttpDownloader::downloadToFileResume(url, dest, progress, cancel, user, pass,
  //       expectedTotal) -> DownloadError —— 断点续传下载器; 本地无文件时整包下载,
  //       expectedTotal 传 0(旧文件已删, 无需 416 短路逻辑)。
  const auto result =
      HttpDownloader::downloadToFileResume(s->url, s->dest, progress, &s->cancel,
                                           /*username*/ "", /*password*/ "",
                                           /*expectedTotal*/ 0);

  // ⑥ 汇总(成功/失败/取消都算一轮, 全部记录)。
  s->endMs.store(millis());
  s->result.store(static_cast<int>(result));
  s->phase.store(result == HttpDownloader::OK ? 3 : 4);
  const uint32_t elapsed = s->endMs.load() - s->startMs.load();
  const char* verdict =
      (result == HttpDownloader::OK) ? "OK" : (s->cancel ? "CANCELLED" : "FAILED");
  LOG_INF(TAG, "download %s: result=%d bytes=%s elapsed=%lu.%lus avg=%s", verdict,
          static_cast<int>(result), fmtBytes(s->downloaded.load()).c_str(),
          static_cast<unsigned long>(elapsed / 1000u),
          static_cast<unsigned long>((elapsed % 1000u) / 100u),
          fmtSpeed(s->downloaded.load(), elapsed).c_str());

  // ⑦ 收尾: 关连接池(回收 keep-alive TLS 连接的 ~13KB) + 关射频(省电, 与 downloadThreadEntry
  //    末尾同一套; cancel 中止路径同样执行, 保证退出测速页不留射频)。
  HttpDownloader::closeCachedConnections();
  if (WiFi.getMode() != WIFI_OFF) {
    LOG_INF(TAG, "power down Wi-Fi radio");
    WiFi.mode(WIFI_OFF);
  }

  // ⑧ 整场记录落盘 /wspd_log.log(覆盖写: 头 + 采样行 + 汇总, 一次写完, 不影响下载期速度)。
  {
    std::string out;
    out.reserve(4096 + s->samples.size() * 96);
    out += "==== WSPD session ====\n";
    out += "url=" + s->url + "\n";
    out += "dest=" + s->dest + "\n";
    out += "verdict=" + std::string(verdict) + "\n";
    out += "result=" + std::to_string(static_cast<int>(result)) + "\n";
    out += "bytes=" + fmtBytes(s->downloaded.load()) + "\n";
    char hdr[96];
    snprintf(hdr, sizeof(hdr), "elapsed=%lu.%lus avg=%s\n\n",
             static_cast<unsigned long>(elapsed / 1000u),
             static_cast<unsigned long>((elapsed % 1000u) / 100u),
             fmtSpeed(s->downloaded.load(), elapsed).c_str());
    out += hdr;
    for (const auto& l : s->samples) {
      out += l;
      out += "\n";
    }
    HalFile f;
    // 作用: Storage.openFileForWrite(tag, path, f) —— 以截断模式打开 SD 写句柄(整场记录覆盖写)。
    if (Storage.openFileForWrite(TAG, kLogPath, f)) {
      // 作用: HalFile::write(buf, len) —— 把文本块写入文件; 返回实际写入字节数。
      f.write(out.data(), out.size());
      f.close();
      LOG_INF(TAG, "session log written: %s (%u bytes, %u samples)", kLogPath,
              (unsigned)out.size(), (unsigned)s->samples.size());
    } else {
      LOG_ERR(TAG, "open %s for write failed (summary in serial log only)", kLogPath);
    }
  }

  s->finished.store(true);
  return nullptr;
}

#endif  // LOG_WRITE_SDCARD
