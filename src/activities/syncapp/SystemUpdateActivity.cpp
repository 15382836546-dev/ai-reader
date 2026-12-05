// ===========================================================================
// SystemUpdateActivity.cpp — "System Update" 升级界面实现
// ---------------------------------------------------------------------------
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <ArduinoJson.h>  → JsonDocument / deserializeJson(解析 getUpdateInfo 的 JSON 响应)。
//   <GfxRenderer.h>  → GfxRenderer 渲染器: clearScreen / drawText(fontId,x,y,text,black,style) /
//                       getTextWidth / getLineHeight / displayBuffer / Color 枚举 / EpdFontFamily(BOLD/REGULAR)。
//   <WiFi.h>         → WiFi 对象: status()/localIP()/SSID()/mode(); WL_CONNECTED / IPAddress(判断是否连上)。
//   <Logging.h>      → LOG_DBG/LOG_ERR/LOG_INF(模块日志)。
//   "components/UITheme.h" → GUI 宏(UITheme::getInstance()): drawButtonHints 画底部按钮提示。
//   "fontIds.h"      → UI_12_FONT_ID(12pt, 顶部状态行 BOLD) / UI_12_FONT_ID(10pt, 更新内容)。
//   "MappedInputManager.h" → wasPressed(Button::Back/Confirm); mapLabels(...) 把物理键重排为 4 个标签。
//   "network/ReaderApi.h"  → ReaderApi::getUpdateInfo() —— 取更新信息(阻塞 TLS, 必须在 pthread 内调)。
//   "network/HttpDownloader.h" → HttpDownloader::downloadToFile(url,dest,progress,cancel) —— 下载固件 + 进度回调。
//   "network/WifiReconnect.h" → connectSavedWifiBlocking(ssid,password,tag,ms) 后台线程连 Wi-Fi;
//                               wifiRequestActive() 取消待执行的延迟关闭;
//                               wifiScheduleDeferredOff(ms) 延迟关射频(keep-alive, 避免退出即关又开)。
//                               [2026-09-04] 本界面 Wi-Fi 策略(与 PhonePushActivity 不同): 进入即
//                               wifiRequestActive(), 三个 worker(fetch/download/apply)全程【不】排
//                               deferred off, 射频只在 onExit() 关一次。理由见 onExit() 注释。
//   "network/TaskWorker.h"    → TaskWorker::instance().submit(fn) —— 把阻塞网络任务交常驻 pthread 执行
//                               (HTTPS/wolfSSL 依赖 pthread-local-storage, 绝不可进 raw-FreeRTOS 任务)。
//   "WifiCredentialStore.h"   → WIFI_STORE 宏: load()/getCredentials() 取已存凭据(NVS 后端, 主线程读)。
// ===========================================================================

#include "SystemUpdateActivity.h"

#include <ArduinoJson.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <WiFi.h>
#include <esp_system.h>  // esp_restart(): 刷写完成后软重启进新固件
#include <ctime>   // [2026-12-03 v8] gmtime_r/strftime: data.time(unix 秒) → "YYYY-MM-DD" 发布日期
#include <cstdlib> // [2026-12-03 v8] strtoull: 服务端时间字符串转数值

#include <util/TaskWatchdog.h>  // resetTaskWatchdogIfSubscribed(): 阻塞轮询期间喂任务看门狗(本项目 TWDT=5s)

#include "SdCardFontSystem.h"  // [2026-12-03] 全局 sdFontSystem: suppressForUiOnlyPage()/releaseForUiOnlyPage() —— 与传书页同款, 进页卸载 SD 字体+抑制重载, 退出恢复

#include <vector>

#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "uiTypography.h"  // [2026-11-26] kUiTitleFontId / kUiOnlyPointSize: 界面统一排版常量
#include <I18n.h>        // tr(id) 宏: 展开为 I18n::getInstance().get(StrId::id)，自动为裸标识符补全 StrId:: 前缀
#include "I18nKeys.h"    // StrId 枚举: STR_WIFI_STATUS_CONNECTED 等字符串 ID 定义
#include "network/HttpDownloader.h"
#include "network/OtaUpdater.h"
#include "network/FirmwareFlasher.h"  // firmware_flash::flashFromSdPath(OTA 落地: raw write + ota_boot::switchTo, 绕开 patch 固件运行时 esp_image_verify)
#include <HalStorage.h>              // HalFile / Storage: 下载前检查 Cloud/<version> 缓存是否完整
#include <FsHelpers.h>               // FsHelpers::checkFileExtension(name, ".bin"): 大小写不敏感后缀判定(清缓存用)
#include "network/TaskWorker.h"
#include "network/WifiReconnect.h"
#include <HalDisplay.h>     // 全局 display: releasePrevFrameBuffer()/ensurePrevFrameBuffer()/forceFullClearNext()/forceSoftClearNext()/getPrevFrameBuffer()
#include <esp_heap_caps.h>  // heap_caps_get_largest_free_block: 释放 _prevFb 前后打印【最大连续块】(largest 才是 TLS 握手的真正瓶颈)
#include "SilentRestart.h"  // silentRestart(): 低堆恢复失败兜底(软重启整理堆碎片, 跳过启动屏直进主页)

// 日志标签 + Wi-Fi 延迟关闭宽限期(与 PhonePushActivity 保持一致: 10s)。
static constexpr char TAG[] = "SystemUpdate";
// [2026-09-04] 本常量现在【只】用于 onExit(): 界面存活期间射频常开, 退出后才排这个宽限期关闭。
//   worker 内部不再各自排 deferred off(详见 onExit 注释里的根因说明)。
static constexpr unsigned long kWifiDeferMs = 10000;

// DNS 就绪等待的最长时间(仅用于"刚连上 Wi-Fi 就发起 HTTPS"的场景, 见 waitDnsReady 注释)。
static constexpr unsigned long kDnsReadyTimeoutMs = 8000;

// [2026-09-05] 确认更新后 "Updating..." 提示的停留时间: 必须 ≥ 一次 e-ink 完整刷新耗时
//   (FAST_REFRESH 约 300~700ms), 保证用户真的看到提示, 之后才启动下载/刷写。
static constexpr unsigned long kPrepareHoldMs = 900;

// [2026-09-12 移植 CloudBookDownloadActivity] 首帧渲染完成后才释放 _prevFb 的延迟(ms)。值取 1500 与
//   PhoneTransferActivity / CloudBookDownloadActivity 对齐(进入界面先刷首帧, 给首帧充分时间推到面板再回收
//   52KB 差分基准帧); 释放过早会打断首帧差分。释放成功后才起查询 worker。
static constexpr unsigned long kReleasePrevFbDelayMs = 1500;

// [2026-12-03 UI v8e 用户确认设计图] 进度展示改连续圆角条+百分比(替换旧 5 档分段条)。
//   重绘节流从"每 20% 一档"细化为每跨过 10% 一刷(黑基 DU 差分只刷条变化区, 刷新代价可控);
//   屏上只显示步进值(lastStage_*10), 不出现档间值 —— 渲染与重绘触发严格同源。
static constexpr int kPctStep = 10;                 // 重绘步进: 每跨过 10% 一刷
static constexpr int kPctSteps = 100 / kPctStep;    // 步进档数(终态钉值 = 10)

// 【作用】从 URL 里取出主机名, 供 DNS 预热探测用: "https://host/path?q=1" -> "host"。
//         纯字符串处理, 不联网、不分配额外缓冲(只返回子串)。
// 【入参】url —— 完整 URL(可带 scheme / 端口 / 路径 / query)。
// 【返回值】std::string —— 主机名; 无 scheme 时返回从开头到第一个分隔符为止的部分。
static std::string hostFromUrl(const std::string& url) {
  const std::string scheme = "://";
  const auto p = url.find(scheme);
  const size_t start = (p == std::string::npos) ? 0 : p + scheme.size();  // 跳过 "scheme://"
  // 主机名终止符: 路径 / 端口 / query / fragment 任一。
  const size_t end = url.find_first_of("/:?#", start);
  return (end == std::string::npos) ? url.substr(start) : url.substr(start, end - start);
}

// 【作用】连上 Wi-Fi 后, 轮询解析 host 直到成功(或超时), 确认 DNS 子系统真正可用。
//   【为什么需要】现场日志(2026-09-04)实证的竞态:
//     [374234] connectSavedWifiBlocking: connected, ip=192.168.31.20
//     [374237] wolfSSL GET ...           ← 拿到 IP 后仅 3ms 就发起 HTTPS
//     [374287] hostByName(): DNS Failed for 'read.ai-calendar.cn' with error '-54'
//     [374314] hostByName(): DNS Failed ... '-54'   ← 27ms 后重试仍失败
//   根因: connectSavedWifiBlocking 的"连上"判据是 WL_CONNECTED + 拿到非 0 IP, 但此时 LwIP 的
//   ARP 表还没有网关 MAC / DHCP 的 DNS server 尚未落定, DNS 查询包发不出去 → 直接失败, 且
//   几十毫秒内的重试同样来不及。先用本函数把 DNS 轮询到成功, 后续 TLS 握手就不会撞这个窗口。
//   Wi-Fi 本就已连(热连接)时, 本函数通常首次解析即成功(走 LwIP DNS 缓存), 开销可忽略。
// 【入参】host —— 要解析的主机名(取下载 URL 的 host, 探测的就是真实目标, 不引入额外域名依赖);
//        tag   —— 日志标签; timeoutMs —— 最长等待毫秒(默认 kDnsReadyTimeoutMs)。
// 【返回值】bool —— true=DNS 已能成功解析; false=host 为空或超时仍失败。
static bool waitDnsReady(const std::string& host, const char* tag, unsigned long timeoutMs = kDnsReadyTimeoutMs) {
  if (host.empty()) {
    LOG_ERR(tag, "waitDnsReady: empty host, skip");
    return false;
  }
  const unsigned long startMs = millis();
  while (millis() - startMs < timeoutMs) {
    IPAddress ip;
    // 作用: WiFi.hostByName(host, ip) -> int, 阻塞解析域名。
    //   链路: WiFiGenericClass::hostByName(WiFiGeneric.cpp:1031) → Network.hostByName
    //         (NetworkManager.cpp:45) → lwip_getaddrinfo; 成功 return 1, 失败 log_e + return err。
    //   【返回值陷阱】失败时返回的是 EAI/err_t 码, 可能是【正】数(如 EAI_NONAME=1), 与成功的 1 撞车,
    //   所以"!= 0"单独不可靠。但 NetworkManager.cpp:52 在入口就把 aResult 清零, 且失败路径不改它
    //   ⇒ 可靠判据是 ip != 0.0.0.0(这里两个条件同时判, 与关系, 任一为假即视为未就绪)。
    if (WiFi.hostByName(host.c_str(), ip) != 0 && ip != IPAddress(0, 0, 0, 0)) {
      LOG_INF(tag, "dns ready: %s -> %s (waited %lu ms)", host.c_str(), ip.toString().c_str(), millis() - startMs);
      return true;
    }
    delay(250);  // 小步进轮询: 给 ARP / DHCP / DNS 落定的时间
    yield();     // 让出 CPU, 让 WiFi/LwIP 任务推进
    // 作用: resetTaskWatchdogIfSubscribed() 喂任务看门狗(本项目 TWDT=5s), 阻塞轮询必须周期调用。
    resetTaskWatchdogIfSubscribed();
  }
  LOG_ERR(tag, "dns not ready after %lu ms: %s", timeoutMs, host.c_str());
  return false;
}

// 【作用】[2026-09-12 移植 CloudBookDownloadActivity] worker 侧"UI 全刷周期"闸门: 渲染(drawProgressBar/displayBuffer)
//         会按需把已释放的 _prevFb(~52KB 差分基准帧)重新分配回来; 若 TLS 握手与这次 52KB 分配在【同一时刻】
//         交错发生, 300KB 无 PSRAM 堆会被打散成无法容纳 wolfSSL 记录缓冲(8KB×2)+结构(~6KB)+大数运算临时堆的
//         连续块 → 握手报 -112/-342(现场 OOM: free=3.2KB/largest=2.7KB/minFree=0.6KB)。本函数让 worker 在每次
//         TLS 握手前等 uiPhase 回 0(= _prevFb 已释放、堆最大可用), 把握手安排在内存最充裕的窗口里。
//         uiPhase 由 loop(): 释放 _prevFb 后置 0, 由 render(): 即将(重)分配 _prevFb 前置 1、displayBuffer 返回后置 0。
//         【与 CloudBook 的差异】SystemUpdate 只有"一次查询 + 一次下载"两次独立 TLS, 没有逐项完成驱动的多周期全刷,
//         故这里只以 uiPhase==0 为门控(不消费 termSeq/uiAckSeq 三向握手的"已认领"语义); 二者仍保留在 ctx_ 中供扩展。
// 【入参】ctx — 更新上下文(读 uiPhase 原子量, loop 写 / worker 读)。
// 【返回值】无。超时(10s)放行——宁可冒一次握手失败也不卡死(用户可 Retry 重下)。
// 【取消】ctx->cancelled 置位立即返回, 不多等。
static void waitPrevFbReleased(UpdateCtx& ctx) {
  // 等 uiPhase 回 0(网络期, _prevFb 已释放)。每 50ms 探一次, 上限 200 次 = 10s。
  for (int w = 0; w < 200 && !ctx.cancelled && ctx.uiPhase.load() != 0; ++w) {
    delay(50);  // 小步进轮询: 给 loopTask 完成释放 + 渲染收尾的时间
    yield();    // 让出 CPU, 让渲染 / loopTask 推进
    // 作用: resetTaskWatchdogIfSubscribed() 喂任务看门狗(本项目 TWDT=5s), 阻塞轮询必须周期调用。
    resetTaskWatchdogIfSubscribed();
  }
  if (!ctx.cancelled && ctx.uiPhase.load() != 0) {
    LOG_ERR(TAG, "waitPrevFbReleased timeout (uiPhase still 1), proceed anyway");
  }
}

// 刷写进度回调的上下文: 把 OtaUpdater 实例与共享 ctx 绑在一起, 供 C 风格进度回调读进度。
// (OtaUpdater::ProgressCallback 签名是 void(*)(void*), 不能捕获 lambda, 故用此结构透传。)
// 【作用】firmware_flash::flashFromSdPath 的进度回调(3 参数: written/total/ctx, C 风格函数指针):
//         换算百分比写进 ctx->applyPct 供 UI 轮询(每整百分比一调, UI 侧 loop() 再节流到 10%)。
// 【入参】written —— 已写入 OTA 分区的字节; total —— 固件总字节; p —— UpdateCtx*。
void sysApplyProgressCb(size_t written, size_t total, void* p) {
  auto* ctx = reinterpret_cast<UpdateCtx*>(p);
  ctx->applyPct = total ? static_cast<int>(written * 100 / total) : 0;
}

// ===========================================================================
// 生命周期
// ===========================================================================

void SystemUpdateActivity::onEnter() {
  Activity::onEnter();
  ctx_ = std::make_shared<UpdateCtx>();
  // [2026-12-03 用户指令·与传书页(CrossPointWebServerActivity)同款] 进入即全量卸载 SD 字体
  //   + 抑制重载: 本页全部 UI 文案(tr() 固定串 + 接口 ASCII 字段, 英/中/日)字形都在 flash
  //   (拉丁多字号 + 烘焙 CJK 14pt, main.cpp kCjkFallbackHostFontIds 已把 NOTOSANS_14 槽
  //   登记到 flashCjk14)。实测不卸载的后果: 中文长文持续走 SdCardFont 的 glyph 读取路径,
  //   字形 arena 反复自愈+DROP(low-heap), largest 被压到 3.9KB(tofu) —— 而下载/刷写才是
  //   本页真正的内存大头, 任何字形缓存都不许和它抢堆。卸载同时省回开机 14pt 实例的
  //   ~8KB, TLS 握手窗口更宽裕(取舍与传书页中文 SSID 一致, 内存优先, 用户拍板)。
  //   【持锁】unloadForIdle 会 delete 字体对象 → 必须持 RenderLock(ActivityManager 调
  //   onEnter 前 RenderLock 已释放, 必须自取, 见 ActivityManager.cpp:214 注释)。
  //   【抑制】onExit releaseForUiOnlyPage() 前, 渲染线程的 CJK miss 钩子不会把 SD 字体
  //   重载回来(先置 reloadSuppressed_ 再卸载, 顺序保证无窗口)。
  {
    RenderLock lock(*this);
    sdFontSystem.suppressForUiOnlyPage(renderer);
  }
  // [2026-09-12 移植 CloudBookDownloadActivity] 进入即刷 LOADING 首帧, 但【不】立刻提交查询 worker。
  //   旧逻辑 onEnter 直接 startFetch() → fetchTrampoline 立即跑 getUpdateInfo(TLS 握手),
  //   此时 _prevFb(52KB) 尚未释放, 与握手争 300KB 堆 → OOM(free=3.2KB/largest=2.7KB)。
  //   新流程: 先 requestUpdate 把 "Checking..." 推上屏, 由 loop() 在"首帧渲染完成 + 延时"后释放 _prevFb,
  //   释放成功(uiPhase=0)才经 pendingStartFetch_ 提交 fetchTrampoline, 让 TLS 握手在堆最充裕时分配。
  //   凭据解析 / 提交动作仍由 startFetch() 完成, 只是触发时机从 onEnter 改到 loop 释放窗口。
  state_ = State::LOADING;
  pendingStartFetch_ = true;   // 标记: 首帧后由 loop 释放 _prevFb 再起查询
  requestUpdate();             // 先刷 "Checking..." 首帧(渲染任务异步进行)
  enterMs_ = millis();         // 首帧上屏时刻, 作为 loop 释放 _prevFb 的延时基准
}

void SystemUpdateActivity::onExit() {
  // 标记取消: 后台 worker 看到后丢弃查询结果 / 中止下载, 不访问已销毁的界面。
  if (ctx_) {
    ctx_->cancelled = true;
    ctx_->cancel = true;
  }
  // [2026-11-11 用户指令] 退出即回收会话堆, 【不静默重启】: ctx_ 持有本轮 TLS/JSON/下载上下文
  //   (JsonDocument 内存池 + 数枚 std::string), 是更新页会话堆占用的主因 —— 原样带着回设置页
  //   会让后续大块分配变紧(实测链路: 更新页退出 → 设置页退出时 largest<50KB → 触发低堆重启)。
  //   worker 侧持有 shared_ptr 副本, cancel 已置位, worker 收尾后其副本自动释放; 本处 reset
  //   只减 UI 侧引用, 无悬空。回收后直接正常返回设置页。
  ctx_.reset();
  // [2026-09-08] 下载/刷写期间释放了 _prevFb(差分基准帧, ~52KB DRAM), 退出前必须重建,
  //   否则下一个界面(ActivityManager 切到 SyncAppActivity 等)差分刷新拿不到基准 → 残影/黑屏。
  //   参考 CloudBookDownloadActivity::onExit 的 ensure+全清恢复范式。
  // [2026-11-09 黑基准差分] 先退出黑基模式(无条件调, 幂等): 必须在下方 ensurePrevFrameBuffer/
  //   drawPopup 任何推屏之前 —— 黑基开着时这些推屏会走黑基分支(拿黑台账差分), 而 ensure 重建的
  //   _prevFb 是全白, 两套基准错位; 兜底 toast 推屏同理。关闭后恢复驱动"prev==nullptr 写全白"
  //   默认语义, 下一屏 forceFullClearNext 全清即完成白底重建(与电脑/手机/热点传输 onExit 一致)。
#ifdef FLASH_SOFT_DU
  // [2026-11-10 黑基常开化] 黑基为全局默认, 退出【不关】(下一页无缝衔接黑基差分); 下方
  //   "重建 _prevFb + 全清恢复白底"块整体跳过 —— ensure 在黑基下恒 true 不分配, 无失败即无
  //   silentRestart 路径; forceFullClear 预约省掉(下一页黑基差分本就无闪过渡)。幂等回收一次
  //   _prevFb 作防御(黑基常开下理应为 null), 会话标志复位保干净。
  display.releasePrevFrameBuffer();
  prevFbReleased_ = false;
  prevFbReallocated_ = false;
#else
  display.setBlackBaseMode(false);
  if (prevFbReleased_ || prevFbReallocated_) {
    if (display.ensurePrevFrameBuffer()) {
      // [2026-11-06 白刷→黑刷] forceSoftClearNext()(LUT_SOFT 白闪 ~600ms)改 forceFullClearNext()
      //   (LUT_GC 黑闪 ~880ms): 用户指令"所有触发白刷的操作都改成黑刷"。重建的基准=全白,
      //   必须全清防残留, 全清语义不变, 仅过渡形态白闪→黑闪。
      display.forceFullClearNext();
      LOG_INF(TAG, "restored _prevFb on exit (SystemUpdate, GC full refresh armed)");
    } else {
      // [2026-11-11 用户指令] 退出不再静默重启, 回收内存后直接返回设置页。
      //   原逻辑: 堆碎片重建 _prevFb 失败 → recordNavigation + "正在跳转"toast + silentRestart
      //   (整机重启代价过大)。现在: ctx 已在上方 reset(大块堆已回收), 下一页首帧 displayBuffer
      //   会按需重试 ensure —— 此刻堆更宽裕通常能重建成功; 即便基准暂时缺失, 设置页全幅重绘
      //   也能兜底, 不值得为它重启整机。
      LOG_ERR(TAG, "ensurePrevFrameBuffer failed on exit, ctx released, return without restart");
      // 不 return: 落到下方 prevFbReleased_/prevFbReallocated_ 复位 + 正常退出链路。
    }
    prevFbReleased_ = false;
    prevFbReallocated_ = false;
  }
#endif
  // [2026-09-04] 本函数是本界面生命周期内【唯一】的 Wi-Fi 关闭点(延迟关射频, 宽限期内若用户
  //   秒级再进入仍可省一次重连)。
  //   改前: fetchTrampoline / downloadTrampoline 各自在收尾时 wifiScheduleDeferredOff(10s),
  //   而用户从"看到更新说明"到"点确认下载"往往超过 10s → 射频已被关 → downloadTrampoline 检测到
  //   未连又走一次 connectSavedWifiBlocking(扫描+关联+DHCP, 秒级) → 紧接着发起 HTTPS, 撞上
  //   "刚拿到 IP、ARP/DNS 尚未就绪"的窗口 → hostByName DNS Failed -54(现场日志 374234~374314)。
  //   改后: 界面存活期间射频常开, 下载复用的就是 fetch 阶段那条已经跑通 TLS 的热连接,
  //   既省一次完整重连, 也从源头绕开了上述 DNS 竞态窗口。
  //   代价: 界面停留期间 Wi-Fi 常开(约 70~80mA)。升级界面属短时操作, 且退出即排 10s 宽限关闭, 可接受。
  wifiScheduleDeferredOff(kWifiDeferMs);
  Activity::onExit();

  // [2026-12-03 与传书页同款·退出恢复] 解除重载抑制 —— 回到设置页/阅读器后, 若遇到 flash
  //   烘焙字盖不住的中文(书名等), CJK miss 钩子自动走【全量】路径重载 SD 字体。此时本页
  //   worker 已被 cancel 标记、会话堆(ctx_)已 reset, 堆是空的, 全量恢复安全。
  //   放在 Activity::onExit() 之后与传书页(CrossPointWebServerActivity::onExit)同序。
  sdFontSystem.releaseForUiOnlyPage();
}

// ===========================================================================
// 后台 worker
// ===========================================================================

// 【作用】查询 worker(在 detached pthread 里运行): 确保 Wi-Fi 已连 → 调 ReaderApi::getUpdateInfo → 解析 JSON。
//         先判断 Wi-Fi: 未连且凭据可用则 connectSavedWifiBlocking(扫描先行 + 阻塞轮询); 无凭据/连不上 →
//         置 wifiNotConnected 由 UI 提示"请连接 Wi-Fi"。已连后调 getUpdateInfo(返回空=失败),
//         解析 code: 1=有更新(取 version/url/time/platform, url 非空才认)、0=已最新、其它/失败=fetchFailed。
//         全程不引用 this; 结果在锁内写 + 置 ready; 末尾延迟关射频(让顶部状态行短暂保持 Connected)。
// 【入参】arg — std::shared_ptr<UpdateCtx>*(堆上)。
// 【返回值】nullptr。
void* SystemUpdateActivity::fetchTrampoline(void* arg) {
  std::unique_ptr<std::shared_ptr<UpdateCtx>> holder(reinterpret_cast<std::shared_ptr<UpdateCtx>*>(arg));
  std::shared_ptr<UpdateCtx> ctx = std::move(*holder);

  // [2026-09-12 移植 CloudBookDownloadActivity] TLS 握手前先等 uiPhase 回 0(_prevFb 已释放)。
  //   loop() 在 onEnter 首帧渲染完成后才释放 _prevFb 并置 uiPhase=0, 此刻本 worker 由 loop 提交,
  //   故通常立即通过; 若恰好有渲染在途(载 _prevFb), 则等其走完再握手, 避免 52KB 与 wolfSSL 缓冲交错。
  waitPrevFbReleased(*ctx);

  // ── 0. Wi-Fi 连接判定(凭据已由主线程拷入 ctx, worker 只读) ──
  if (!(WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0))) {
    if (!ctx->hasCred || !connectSavedWifiBlocking(ctx->ssid, ctx->password, TAG, 20000)) {
      LOG_ERR(TAG, "update fetch: Wi-Fi not connected / connect failed");
      {
        std::lock_guard<std::mutex> lk(ctx->mtx);
        ctx->wifiNotConnected = true;
        ctx->ready = true;
      }
      return nullptr;
    }
  }

  // ── 1. 查询更新(阻塞 TLS, 必须在 pthread 上下文) ──
  // 作用: ReaderApi::getUpdateInfo() -> std::string(原始 JSON; 空串=网络失败/超时)。
  const std::string json = ReaderApi::getUpdateInfo();
  LOG_DBG(TAG, "getUpdateInfo:%s", json.c_str());
  bool ok = false;
  int code = 0;
  if (!json.empty()) {
    // 作用: deserializeJson(doc, json) -> DeserializationError, 把响应解析进 doc。
    JsonDocument doc;
    if (deserializeJson(doc, json) == DeserializationError::Ok) {
      code = doc["code"] | 0;  // 顶层 code: 1=有更新, 0=已最新。
      if (code == 1) {
        // [2026-12-03 UI v8·路线 A] data.message 不再解析/渲染(服务端动态中文缺字豆腐,
        //   用户拍板不显示); 改取 time/platform + url 派生字段, 全部 ASCII/数字。
        //   data.version / data.url / data.time / data.platform 可能为 null → 用 "" 兜底。
        const char* v = doc["data"]["version"];
        const char* u = doc["data"]["url"];
        const char* t = doc["data"]["time"];
        const char* p = doc["data"]["platform"];
        ctx->version = v ? v : "";
        ctx->url = u ? u : "";
        ctx->platform = p ? p : "";
        if (!ctx->url.empty()) {
          ok = true;  // url 非空才认为可下载
          // 固件文件名 = url 最后一段(纯 ASCII, 如 "firmware.bin")
          const size_t slash = ctx->url.find_last_of('/');
          ctx->fwFile = (slash == std::string::npos) ? ctx->url : ctx->url.substr(slash + 1);
        }
        // 发布日期: data.time(unix 秒, 服务端时钟) + 固定 UTC+8 → "YYYY-MM-DD"。
        //   纯数学换算, 不依赖设备时钟/SNTP; 解析失败(缺字段/非法)→ releaseDate 留空, UI 显示 "-"。
        const unsigned long long ts = t ? strtoull(t, nullptr, 10) : 0ULL;
        if (ts > 0) {
          const time_t utc8 = static_cast<time_t>(ts + 8ULL * 3600ULL);
          struct tm tmv;
          gmtime_r(&utc8, &tmv);
          char dateBuf[16];
          strftime(dateBuf, sizeof(dateBuf), "%Y-%m-%d", &tmv);
          ctx->releaseDate = dateBuf;
        }
      } else if (code == 0) {
        ok = true;  // 已是最新
      }
    }
  }
  if (!ok) {
    LOG_ERR(TAG, "update fetch failed (json empty=%d, code=%d)", json.empty() ? 1 : 0, code);
  }

  // ── 2. 写结论 + 置 ready(锁内, UI 线程 adoptResult 同锁读, 无竞态) ──
  {
    std::lock_guard<std::mutex> lk(ctx->mtx);
    if (code == 1 && !ctx->url.empty())
      ctx->hasUpdate = true;
    else if (code == 0)
      ctx->isLatest = true;
    else
      ctx->fetchFailed = true;
    // [2026-11-10 移除] 原"记录曾成功 fetch 过 + 当前 SSID"的缓存写入已随顶部状态行
    //   (wifiStatusLine)一并删除 —— 那份缓存唯一用途是给状态行兜底显示"刚连过 <SSID>"。
    ctx->ready = true;
  }
  // [2026-09-04] 不再在此排 deferred off(原先排 10s, 用户读完更新说明再点下载时射频已关,
  //   下载被迫重连并撞 DNS 竞态, 详见 onExit() 注释)。射频统一由 onExit() 关闭。
  return nullptr;
}

// 【作用】清掉 /Cloud 目录下所有固件 .bin 缓存文件(含历史 <version> 子目录里的), 保证每次触发
//         下载都是全新整包(不走断点续传、不吃旧缓存)。只删 .bin 文件, 不删目录、不碰其它类型
//         (书籍/图片缓存不受影响)。
// 【入参】无(路径固定 /Cloud)。
// 【返回值】int —— 实际删除的 .bin 文件个数(0 = 本来就没有缓存)。
// [2026-09-08] 用户要求: System Update 每次触发下载前都清掉旧 bin 缓存重新下载。
static int purgeCloudFirmwareBins() {
  int removed = 0;
  // 作用: Storage.open("/Cloud", O_RDONLY) —— 打开 /Cloud 目录对象; 不存在/非目录直接返回 0。
  HalFile root = Storage.open("/Cloud", O_RDONLY);
  if (!root || !root.isDirectory()) {
    root.close();
    return 0;
  }
  constexpr int kMaxEntries = 128;  // 单目录枚举护栏(坏卡/损坏目录防 openNextFile 不前进死循环, 同 ReadProgressReporter 惯例)
  char name[128];
  // 作用: root.openNextFile() —— 逐个取 /Cloud 下条目; 假对象 = 枚举结束。
  for (HalFile e = root.openNextFile(); e && removed < kMaxEntries; e = root.openNextFile()) {
    // 作用: e.getName(name, len) —— 取条目名(不含路径)。
    e.getName(name, sizeof(name));
    const std::string nm(name);
    if (nm.empty() || nm == "." || nm == "..") continue;
    const std::string full = "/Cloud/" + nm;
    if (e.isDirectory()) {
      // 历史 <version> 子目录(旧版落盘 /Cloud/<ver>/firmware.bin): 进去删其中的 .bin。
      HalFile sub = Storage.open(full.c_str(), O_RDONLY);
      if (!sub || !sub.isDirectory()) {
        sub.close();
        continue;
      }
      char subName[128];
      for (HalFile f = sub.openNextFile(); f && removed < kMaxEntries; f = sub.openNextFile()) {
        f.getName(subName, sizeof(subName));
        const std::string sn(subName);
        if (!sn.empty() && FsHelpers::checkFileExtension(sn, ".bin")) {
          const std::string subFull = full + "/" + sn;
          f.close();
          // 作用: Storage.remove(path) —— 删除该 .bin 文件; 成功计数+1。
          if (Storage.remove(subFull.c_str())) {
            ++removed;
            LOG_INF(TAG, "purge: removed old firmware cache %s", subFull.c_str());
          }
        }
      }
      sub.close();
    } else if (FsHelpers::checkFileExtension(nm, ".bin")) {
      e.close();
      // 作用: Storage.remove(path) —— 删除 /Cloud 根下的 .bin(含本次要重下的 firmware.bin 旧残包)。
      if (Storage.remove(full.c_str())) {
        ++removed;
        LOG_INF(TAG, "purge: removed old firmware cache %s", full.c_str());
      }
    }
  }
  root.close();
  if (removed > 0) LOG_INF(TAG, "purge: %d firmware .bin cache file(s) removed from /Cloud", removed);
  return removed;
}

// 【作用】下载 worker(在 detached pthread 里运行): 确保 Wi-Fi 已连 → HttpDownloader::downloadToFile 下载固件。
//         进度经 progress 回调写原子字段(progressPct/totalBytes); 完成/失败置 downloadDone/downloadFailed。
//         取消(cancel 置位)即中止; 末尾延迟关射频。
// 【入参】arg — std::shared_ptr<UpdateCtx>*(堆上)。
// 【返回值】nullptr。
void* SystemUpdateActivity::downloadTrampoline(void* arg) {
  std::unique_ptr<std::shared_ptr<UpdateCtx>> holder(reinterpret_cast<std::shared_ptr<UpdateCtx>*>(arg));
  std::shared_ptr<UpdateCtx> ctx = std::move(*holder);

  // [2026-09-12 移植 CloudBookDownloadActivity] TLS 握手(DNS 预热 + downloadToFileResume 内部握手)前先等
  //   uiPhase 回 0(_prevFb 已释放)。loop() 进入 DOWNLOADING 后先释放 _prevFb 并置 uiPhase=0, 再经
  //   pendingStartDownload_ 提交本 worker, 故握手在 52KB 已腾出时开始, 避开 -112/-342 老病根。
  waitPrevFbReleased(*ctx);

  // 作用: 下载前确保 Wi-Fi 已连(未连则 connectSavedWifiBlocking; 无凭据/连不上 → 标失败返回)。
  //   [2026-09-04] 正常路径下这里【不会】触发重连: 界面存活期间射频常开(见 onExit 注释),
  //   本分支仅作为"射频被别处关掉"时的兜底。
  if (!(WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0))) {
    LOG_INF(TAG, "update download: Wi-Fi down (unexpected), reconnecting");
    if (!ctx->hasCred || !connectSavedWifiBlocking(ctx->ssid, ctx->password, TAG, 20000)) {
      LOG_ERR(TAG, "update download: Wi-Fi not connected, abort");
      ctx->downloadFailed = true;
      return nullptr;
    }
  }

  // [2026-09-04] DNS 预热: 无论上面的连接是复用的热连接还是兜底重连, 发起 HTTPS 前都先确认
  //   DNS 能解析出目标主机, 避免撞"刚拿到 IP、ARP/DNS 未就绪 → hostByName 报 -54"的窗口
  //   (根因与现场日志见 waitDnsReady 注释)。热连接时通常首次解析即命中 LwIP DNS 缓存, 几乎无开销。
  if (!waitDnsReady(hostFromUrl(ctx->url), TAG)) {
    LOG_ERR(TAG, "update download: DNS not ready, abort");
    ctx->downloadFailed = true;
    return nullptr;
  }

  // 作用: downloadToFileResume(url, dest, progress, cancel) -> DownloadError。
  //   【为什么不用 downloadToFile】固件 5.7MB, 一次性 GET 在受限 TLS 栈(无 PSRAM)上常被服务器/CDN 中途
  //   掐断(实测只收到 ~220KB/5.7MB -> readFixed 判 incomplete -> HTTP_ERROR)。downloadToFileResume 走
  //   bounded-CHUNK 的 Range 续传: 整文件只握一次手, 内层循环逐段(11KB, 2026-11-21 由 7KB 放大, 见 HttpDownloader kChunk 注释)拉取, 连接断开自动重建并从磁盘
  //   have 字节续传(单连接 attempt 内即可把 5.7MB 拉完), 失败保留 partial 供 UI 重试。
  //   progress 收到的是"have+本连接已收"的累计值, total 来自 Content-Range, UI 直接算百分比即可。
  // [2026-09-08] 落盘改为 /Cloud/firmware.bin(不再按版本分目录); 且【每次触发下载】都先
  //   purgeCloudFirmwareBins() 清掉 /Cloud 下(含历史 <version> 子目录)的 .bin 缓存再整包重下,
  //   不再走断点续传/缓存跳过(cachedSkip 已删) —— 语义变为"每次全新下载"(用户 2026-09-08 要求)。
  purgeCloudFirmwareBins();
  const std::string dest = "/Cloud/firmware.bin";
  auto progress = [ctx](size_t downloaded, size_t total) {
    ctx->progressPct = total ? static_cast<int>(downloaded * 100 / total) : 0;
    ctx->totalBytes = total;
  };
  const auto result = HttpDownloader::downloadToFileResume(ctx->url, dest, progress, &ctx->cancel);
  if (ctx->cancel) {
    LOG_INF(TAG, "update download cancelled");
    return nullptr;
  }
  ctx->downloadDone = (result == HttpDownloader::DownloadError::OK);
  ctx->downloadFailed = (result != HttpDownloader::DownloadError::OK);
  // [2026-11-09 SD 读写失败细分] FILE_ERROR = 本地落盘失败(mkdir /Cloud false / open 写失败),
  //   典型根因: 静默重启回设置页后 SD 卡未挂载(Storage 无 ready 守卫, 全部静默 false)。
  //   RETRY 态据此切换"关机重新拔插 SD 卡"文案; 网络类失败(HTTP_ERROR)不置位, 保持续传文案。
  ctx->downloadFileError = (result == HttpDownloader::DownloadError::FILE_ERROR);
  LOG_INF(TAG, "update download %s -> %s (result=%d)", ctx->url.c_str(), dest.c_str(), (int)result);
  // [2026-09-04] 不再在此排 deferred off: 射频统一由 onExit() 关闭。下载完成后用户还要
  //   点确认进入刷写(APPLYING), 中途关射频再开毫无必要。
  return nullptr;
}

// 【作用】刷写 worker(在 detached pthread 里运行): 调 firmware_flash::flashFromSdPath 把已下载到 SD 的
//         固件.bin 经 raw esp_partition_write 写入下一个 OTA app 分区, 再 ota_boot::switchTo 写 otadata
//         (绕开 patch 固件运行时 esp_image_verify); 进度经 sysApplyProgressCb 写 applyPct,
//         完成/失败置 applyDone/applyFailed。全程不引用 this。
// 【入参】arg — std::shared_ptr<UpdateCtx>*(堆上)。
// 【返回值】nullptr。
void* SystemUpdateActivity::applyTrampoline(void* arg) {
  std::unique_ptr<std::shared_ptr<UpdateCtx>> holder(reinterpret_cast<std::shared_ptr<UpdateCtx>*>(arg));
  std::shared_ptr<UpdateCtx> ctx = std::move(*holder);

  // [2026-09-05 修复] 之前用 OtaUpdater::installFromFile(内部 esp_ota_set_boot_partition), 但本固件经
  //   patch_firmware_image.py 修补, 运行时 esp_image_verify 会拒(bogus efuse-blk-rev) → otadata 不指向新槽
  //   / set 失败 → 重启回旧固件(现象: 更新后没切到新 app)。改走与 SdFirmwareUpdateActivity 一致的
  //   firmware_flash::flashFromSdPath: raw esp_partition_erase_range + esp_partition_write + ota_boot::switchTo
  //   绕开运行时校验(web flasher 同方案, 已验证可用; FirmwareFlasher.h 头注释亦要求 OTA 路径落此函数)。
  const std::string dest = "/Cloud/firmware.bin";  // 与 downloadTrampoline 落盘路径一致[2026-09-08 改]
  LOG_INF(TAG, "apply: flashing cached firmware %s into next OTA slot", dest.c_str());
  const auto res = firmware_flash::flashFromSdPath(dest.c_str(), sysApplyProgressCb, ctx.get());
  if (res == firmware_flash::Result::OK) {
    ctx->applyDone = true;
    LOG_INF(TAG, "firmware applied; will reboot into new image");
  } else {
    ctx->applyFailed = true;
    LOG_ERR(TAG, "firmware apply failed: %s", firmware_flash::resultName(res));
  }
  // 刷写阶段不需要网络(固件已在 SD 上), 射频由 onExit() 统一关闭; 失败回到界面时网络仍热, 重试无需重连。
  return nullptr;
}

// 【作用】发起刷写(主线程): 复位刷写原子标记, 提交 applyTrampoline 到 TaskWorker(后台 pthread), 状态切 APPLYING。
// 【入参】无。【返回值】无。
void SystemUpdateActivity::startApply() {
  ctx_->applyPct = 0;
  ctx_->applyDone = false;
  ctx_->applyFailed = false;
  state_ = State::APPLYING;
  lastApplyStage_ = 0;  // [2026-12-03 v8e] 10% 步进制: 从 0% 起画

  // [2026-09-12 移植 CloudBookDownloadActivity] 与 startDownload 同款门控: 不立即提交刷写 worker, 改置
  //   pendingStartApply_, 由 loop() 在 APPLYING 分支释放 _prevFb 并置 uiPhase=0 后再提交。
  //   刷写本身不走网络, 但 OTA 分区擦写 + 进度回调仍吃 DRAM, 释放 52KB 基准帧可显著降低碎片风险。
  pendingStartApply_ = true;
  requestUpdate();
}

// ===========================================================================
// UI 线程侧
// ===========================================================================

// 【作用】发起一次更新查询(主线程): 解析 Wi-Fi 凭据拷入 ctx, 复位结论字段, 提交 fetchTrampoline 到 TaskWorker。
//         队列满则退回失败兜底(置 fetchFailed + ready, UI 显示 Retry)。
// 【入参】无。【返回值】无。
void SystemUpdateActivity::startFetch() {
  // 进入联网界面 / 重试时调用——标记 Wi-Fi 仍需开启(取消任何待执行延迟关闭),
  // 对齐 PhonePushActivity::startCloudListLoad 开头 wifiRequestActive() 的写法(keep-alive 契约见 WifiReconnect.h)。
  wifiRequestActive();
  // 作用: WIFI_STORE.load() 走 NVS(主线程安全), 取已存凭据; 凭据解析参考 PhonePushActivity::startCloudListLoad
  //   同款逻辑——优先用"上次连过的 SSID"(getLastConnectedSsid + findCredential), 否则退而取凭据列表里第一个
  //   (getCredentials().front()); ssid/password 按值拷入 ctx, worker 只读、不碰存储。
  WIFI_STORE.load();
  const auto& creds = WIFI_STORE.getCredentials();
  if (!ctx_) ctx_ = std::make_shared<UpdateCtx>();
  failIsDownload_ = false;  // [2026-09-05] 本轮是"重新查询": RETRY 文案/Confirm 行为回到查询语义
  {
    std::lock_guard<std::mutex> lk(ctx_->mtx);
    ctx_->ready = false;
    ctx_->cancelled = false;
    ctx_->hasUpdate = false;
    ctx_->isLatest = false;
    ctx_->wifiNotConnected = false;
    ctx_->fetchFailed = false;
    ctx_->releaseDate.clear();
    ctx_->platform.clear();
    ctx_->fwFile.clear();
    ctx_->version.clear();
    ctx_->url.clear();
    // [2026-11-10 移除] 原 SSID 缓存清零(wifiWasConnected/connectedSSID)已随状态行一并删除。
  }
  // 凭据解析: 优先 lastSsid, 否则取列表首个(与 PhonePushActivity 一致)。
  ctx_->hasCred = false;
  const std::string& lastSsid = WIFI_STORE.getLastConnectedSsid();
  const WifiCredential* cred = nullptr;
  if (!lastSsid.empty()) {
    cred = WIFI_STORE.findCredential(lastSsid);  // 优先用"上次连过的 SSID"
  }
  if (!cred && !creds.empty()) {
    cred = &creds.front();  // 退而取凭据列表里第一个
  }
  if (cred) {
    ctx_->ssid = cred->ssid;
    ctx_->password = cred->password;
    ctx_->hasCred = true;
  }
  resultAdopted_ = false;  // 允许本轮查询结果被采纳
  const auto oldState = state_;  // [2026-10-20 优化] 记录进入前状态, 仅当"状态切换"(RETRY→LOADING)才重绘首帧
  state_ = State::LOADING;

  auto* holder = new std::shared_ptr<UpdateCtx>(ctx_);
  // 改[2026-08 TaskWorker]: 提交到常驻 pthread, 不再运行时 pthread_create(避免堆碎片 rc=12)。
  if (!TaskWorker::instance().submit(std::bind(&SystemUpdateActivity::fetchTrampoline, holder))) {
    LOG_ERR(TAG, "fetch TaskWorker submit failed; fallback to retry prompt");
    delete holder;
    {
      std::lock_guard<std::mutex> lk(ctx_->mtx);
      ctx_->fetchFailed = true;
      ctx_->ready = true;
    }
  }
  // [2026-10-20 优化] 仅当状态确实切换(如 RETRY→LOADING, 显示内容已变)时才重绘首帧:
  //   进入即 LOADING 的首帧已由 onEnter 的 requestUpdate 推出(此刻 _prevFb 仍在, 走正常差分/首帧全清);
  //   此处若再 requestUpdate, 会触发一次"无 _prevFb 基准"的 baseless FULL refresh(全清闪)——
  //   而主体仍是 "Checking..." 毫无变化, 即用户反馈"闪两次"中多余的那一下(日志 35308/35321/35498 实证)。
  //   消除后: 进入仅闪首帧一次; 约 9s 后 fetch 完成切 HAS_UPDATE 因内容变化才再全清一次(合理)。
  if (oldState != State::LOADING) {
    requestUpdate();
  }
}

// 【作用】发起下载(主线程): 复位下载原子标记, 提交 downloadTrampoline 到 TaskWorker, 状态切 DOWNLOADING。
// 【入参】无。【返回值】无。
void SystemUpdateActivity::startDownload() {
  // 作用: 下载全程射频必须常开 —— 撤销任何可能已排定的延迟关闭(与 startFetch 同款 keep-alive 写法)。
  //   正常情况下射频从 onEnter 起就没关过, 本行是纯保险(例如被别的联网界面/后台任务排过 deferred off)。
  wifiRequestActive();
  ctx_->progressPct = 0;
  ctx_->totalBytes = 0;
  ctx_->downloadDone = false;
  ctx_->downloadFailed = false;
  ctx_->downloadFileError = false;  // [2026-11-09 SD 读写失败细分] 本轮重新下载, 清上一轮失败类型
  ctx_->cancel = false;
  state_ = State::DOWNLOADING;
  lastStage_ = 0;  // [2026-12-03 v8e] 10% 步进制: 从 0% 起画

  // [2026-09-12 移植 CloudBookDownloadActivity] 不再在此立即提交下载 worker: 此刻 _prevFb 仍被渲染占用(~52KB),
  //   立即握手会与它争 300KB 堆 → -112/-342。改为置 pendingStartDownload_, 由 loop() 在 DOWNLOADING 分支
  //   释放 _prevFb 并置 uiPhase=0 后, 才真正提交 downloadTrampoline, 保证 TLS 握手在堆最充裕窗口进行。
  pendingStartDownload_ = true;
  requestUpdate();  // 先把 "Downloading..." 0% 状态刷上屏(PREPARING 已刷过 "Updating...")
}

// 【作用】进入 "Updating..." 过渡态(PREPARING): 只切状态 + 记时 + 请求重绘, 不做任何阻塞动作。
//         真正的下载/刷写由 loop() 在 kPrepareHoldMs 后启动(见 loop 的 PREPARING 分支)。
//         [2026-09-05] 背景: 原先 Confirm 后直接 startDownload(), 而 startDownload 内部的
//         wifiRequestActive() / DNS 预热 / TLS 握手/首字节等待可能耗时数秒, 期间屏幕仍停在
//         HAS_UPDATE 画面一动不动 → 用户判定"卡住"。这里先把反馈画出来再干活。
// 【入参】apply —— true=过渡结束后刷写 OTA(startApply); false=下载固件(startDownload)。
// 【返回值】无。
void SystemUpdateActivity::beginPrepare(bool apply) {
  pendingApply_ = apply;
  prepareStartMs_ = millis();
  state_ = State::PREPARING;
  LOG_INF(TAG, "user confirmed update; showing 'Updating...' before %s", apply ? "apply" : "download");
  requestUpdate();  // 作用: 置脏标记, 由 renderTask 在下一帧把 "Updating..." 刷上屏。
}

// 【作用】UI 线程在 loop() 每帧调用: 若查询 worker 已完成且未被取消, 按结论切 state_ 并 requestUpdate。
// 【入参】无。【返回值】bool —— true=本帧已采纳结果(调用方无需再处理)。
bool SystemUpdateActivity::adoptResult() {
  if (resultAdopted_ || !ctx_) return false;
  std::lock_guard<std::mutex> lk(ctx_->mtx);
  if (!ctx_->ready) return false;  // worker 还没完成: 本帧不做事
  if (ctx_->cancelled) {           // 界面已退出: 丢弃结果
    resultAdopted_ = true;
    return false;
  }
  resultAdopted_ = true;

  if (ctx_->wifiNotConnected || ctx_->fetchFailed)
    state_ = State::RETRY;  // 超时 / Wi-Fi 未连 → Retry
  else if (ctx_->hasUpdate)
    state_ = State::HAS_UPDATE;  // code==1 → 有更新
  else if (ctx_->isLatest)
    state_ = State::LATEST;  // code==0 → 已最新
  else
    state_ = State::RETRY;  // 兜底(未知 code)
  requestUpdate();
  return true;
}

// ===========================================================================
// 输入循环
// ===========================================================================

void SystemUpdateActivity::loop() {
  // [2026-09-12 移植 CloudBookDownloadActivity] 首帧渲染完成后, 在 loop 释放 _prevFb(~52KB) 并起查询 worker:
  //   释放条件 = 已过首帧延时(kReleasePrevFbDelayMs) + 最近一次绘制请求已实际渲染完成(renderDoneSeq_ 已前进),
  //   避免"释放与在途渲染竞态"把 largest 打散。释放成功后置 uiPhase=0(网络期), 若 pendingStartFetch_ 则此刻
  //   才提交 fetchTrampoline(TLS 握手在堆最充裕时分配), 根治进入即 OOM(free=3.2KB/largest=2.7KB)。
  if (!prevFbReleased_ && enterMs_ != 0 &&
      millis() - enterMs_ > kReleasePrevFbDelayMs &&
      renderDoneSeq_.load() > redrawReqSeq_) {
    const size_t largestBefore = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    display.releasePrevFrameBuffer();  // 释放 ~52KB 连续 DRAM, 给 TLS 握手腾空间
    prevFbReleased_ = true;
    if (ctx_) ctx_->uiPhase.store(0);  // 网络期: _prevFb 已释放, worker 可放手握手
    const size_t largestAfter = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    LOG_INF(TAG, "released _prevFb (SystemUpdate): largest %u -> %u bytes (fetch window)",
            (unsigned)largestBefore, (unsigned)largestAfter);
    // [2026-11-09 黑基准差分·对齐电脑传输] 首帧差分上屏后才开黑基(与 CrossPointWebServerActivity
    //   同款时机): 若在 onEnter 就开, 建立帧(0x10 写黑 + GC 强驱)会打断首帧的 _prevFb 差分过渡,
    //   进场即黑闪。此后本页所有推屏走 LUT_DU_BLACKBASE 差分(~410ms): 下载/刷写进度档变化、
    //   Wi-Fi 状态更新不再 GC 黑闪; QR/文字黑模块由 BB 组 14 帧黑驱拉实(浅字修复)。
    //   建立帧: 面板已有同画面时走静默建立(零闪), 内容变化时走一次 GC; 空闲断屏/异常 RST 由
    //   main.cpp 门控 + FreeInkDisplay _panelResetPending 安全网全局兜底(与电脑传输完全一致)。
    //   黑基分支不使用 _prevFb → 下方 DOWNLOADING/APPLYING 的 ping-pong 释放窗口自然停止
    //   "渲染重建→再释放"振荡(displayBuffer 黑基分支不再 ensure 基准帧), 内存窗口保持释放态。
    display.setBlackBaseMode(true);
    // [2026-11-09 静默建立主动触发] 开黑基后立即重推当前画面(内容与首帧逐字节相同): 黑基分支
    //   建立帧的静默路径(FreeInkDisplay.cpp:823 哈希命中)只向控制器 old RAM 写全黑、不跑波形
    //   → 零闪建立黑基准。若不推这一帧, 第一次内容变化(Checking→有更新卡片)就得兼任建立帧
    //   GC 黑闪一次。此后 fetch 完成/进度/失败页全部走 DU-BB14 差分, 整个会话零黑闪
    //   (本页 5s 空闲断屏已被 main.cpp 黑基门控禁用, 台账不会因断屏 RST 失效)。
    requestUpdate();
    // 首帧已上屏 + _prevFb 已释放 → 此刻才真正提交查询 worker(此前仅渲染首帧)。
    if (pendingStartFetch_) {
      pendingStartFetch_ = false;
      startFetch();  // 内部解析凭据并 submit fetchTrampoline(此刻 _prevFb 已释放, 握手安全)
    }
  }

  // [2026-09-08 / 2026-09-12] 下载/刷写期: 维持 _prevFb 释放窗口(ping-pong)。
  //   渲染(drawProgressBar/displayBuffer)可能把 _prevFb 重建回来, 故每帧若已重建则再次释放, 维持内存窗口。
  //   释放成功(uiPhase=0)后, 若 pendingStartDownload_/pendingStartApply_ 待起, 此刻才提交对应 worker,
  //   保证 TLS 握手(下载) / OTA 擦写(刷写)在 52KB 已腾出时开始。onExit 统一恢复。
  if (state_ == State::DOWNLOADING || state_ == State::APPLYING) {
    if (!prevFbReleased_) {
      display.releasePrevFrameBuffer();
      prevFbReleased_ = true;
      if (ctx_) ctx_->uiPhase.store(0);  // 网络期: _prevFb 已释放
      LOG_INF(TAG, "released _prevFb (SystemUpdate): freed ~52KB DRAM for %s",
              state_ == State::DOWNLOADING ? "download" : "apply");
    } else if (display.getPrevFrameBuffer() != nullptr) {
      display.releasePrevFrameBuffer();  // 渲染把基准帧重建回来了 → 再次释放, 维持窗口
      prevFbReallocated_ = true;         // 标记基准帧曾被重建(内容=全白), onExit 需 ensure+全清恢复
    }
    // 首帧(进入 DOWNLOADING/APPLYING 的首个 render)已把 _prevFb 重建, 此刻已释放 → 提交等待中的 worker。
    if (pendingStartDownload_) {
      pendingStartDownload_ = false;
      auto* holder = new std::shared_ptr<UpdateCtx>(ctx_);
      if (!TaskWorker::instance().submit(std::bind(&SystemUpdateActivity::downloadTrampoline, holder))) {
        LOG_ERR(TAG, "download TaskWorker submit failed");
        delete holder;
        ctx_->downloadFailed = true;
      }
    }
    if (pendingStartApply_) {
      pendingStartApply_ = false;
      auto* holder = new std::shared_ptr<UpdateCtx>(ctx_);
      if (!TaskWorker::instance().submit(std::bind(&SystemUpdateActivity::applyTrampoline, holder))) {
        LOG_ERR(TAG, "apply TaskWorker submit failed");
        delete holder;
        ctx_->applyFailed = true;
      }
    }
  }
  // [2026-09-05] "Updating..." 过渡态: 提示已刷屏, 到点后启动真正的下载/刷写。
  //   放在 Back 键处理【之前】并直接 return → 过渡期间所有按键(Back/Confirm)一律吞掉,
  //   既避免连按重复提交 worker, 也避免用户在刷写前半途退出留下脏状态。
  //   900ms 远小于 TWDT(5s), 无需喂狗; 且本分支不阻塞, 每帧只是判一次时间。
  if (state_ == State::PREPARING) {
    if (millis() - prepareStartMs_ >= kPrepareHoldMs) {
      if (pendingApply_)
        startApply();    // 下载已完成 → 直接刷写 OTA
      else
        startDownload(); // 开始下载固件(内部含射频确认/DNS 预热/TLS 握手, 数秒级)
    }
    return;
  }

  // Back 键: finish() 弹栈回 launchOverSettings 垫栈底的设置页实例(focusIndex=System Update,
  //   selectedSettingIndex 已定位) —— [2026-11-11 修复] 原走 requestGoToSettings() 会新建
  //   设置页(focus=-1 → 选中 index 0=Language), 用户实测"退出回到选中的语言"; 与字体更新页
  //   (FontUpdateActivity Back=finish 弹栈)同构。
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    finish();
    return;
  }

  // [2026-09-03 / 2026-09-12] 移除旧 WAIT_NETWORK 分支: onEnter 现刷首帧后由 loop 在释放 _prevFb 窗口
  //   (pendingStartFetch_)才提交 startFetch()(worker 内主动连网), 不再被动等地也不与握手争堆。
  //   state_ 进入后即 LOADING, 该分支已不可达。

  // 查询中: 等 worker 完成并采纳结果。
  if (state_ == State::LOADING) {
    adoptResult();
    return;
  }

  // 下载中: 轮询进度原子标记, 完成/失败切状态; 节流重绘(变化即重绘, 兜底 10s)。
  if (state_ == State::DOWNLOADING) {
    if (ctx_->downloadDone.load()) {
      lastStage_ = kPctSteps;  // [2026-12-03 v8e] 终态钉到 10(进度回调可能停在 99% 就结束)
      state_ = State::DOWNLOAD_DONE;
      requestUpdate();
      return;
    }
    if (ctx_->downloadFailed.load()) {
      // [2026-09-05] 标记失败来源=下载: RETRY 显示 "Download failed.", Confirm 走重新下载
      //   (而非 startFetch 重新查询接口)。partial 文件保留在 SD(downloadToFileResume 语义),
      //   重新下载会从已落盘字节续传, 不从头来。
      failIsDownload_ = true;
      state_ = State::RETRY;
      requestUpdate();
      return;
    }
    // [2026-12-03 v8e] 10% 步进: 每跨过 10% 重绘一次, 渲染显示 lastStage_*10, 无档间值。
    const int q = ctx_->progressPct.load() / kPctStep;
    if (q != lastStage_) {
      lastStage_ = q;
      requestUpdate();  // 跨过新档 → 重绘(渲染显示新档数)
    }
    return;
  }

  // 下载完成: 弹框提示是否立刻更新(Confirm="Update now" / Back="Later")。
  if (state_ == State::DOWNLOAD_DONE) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      // 进入 APPLYING, 后台把 SD 固件刷进 OTA 分区。
      // [2026-09-05] 同样先走 PREPARING 刷出 "Updating...": 刷写前要读 SD + 擦 OTA 分区,
      //   首字节进度回来前有一段静默, 先给反馈。
      beginPrepare(true);
      return;
    }
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      finish();  // [2026-11-11] 弹栈回设置页(选中 System Update); 原 requestGoToSettings 新建设置页选中 Language
      return;
    }
    return;
  }

  // 刷写中: 轮询进度; 完成→APPLY_DONE(即将重启); 失败→APPLY_FAILED。
  if (state_ == State::APPLYING) {
    if (ctx_->applyDone.load()) {
      lastApplyStage_ = kPctSteps;  // [2026-12-03 v8e] 终态钉到 10(同上, 防停在 9)
      state_ = State::APPLY_DONE;
      requestUpdate();
      return;
    }
    if (ctx_->applyFailed.load()) {
      state_ = State::APPLY_FAILED;
      requestUpdate();
      return;
    }
    // [2026-12-03 v8e] 刷写进度与下载同款 10% 步进, 无时间兜底重绘。
    const int q = ctx_->applyPct.load() / kPctStep;
    if (q != lastApplyStage_) {
      lastApplyStage_ = q;
      requestUpdate();
    }
    return;
  }

  // 刷写完成: 显示"即将重启", 稍候调用 esp_restart() 进入新固件。
  if (state_ == State::APPLY_DONE) {
    delay(800);  // 留时间让 e-ink 刷出 "Restarting...", 延时 <5s 不触发 TWDT
    LOG_INF(TAG, "rebooting into updated firmware");
    esp_restart();  // 作用: 软重启; 二级 bootloader 读 otadata 引导新烧录的 OTA 分区
    return;
  }

  // 刷写失败: 仅 Back 退出(Confirm 无意义)。
  if (state_ == State::APPLY_FAILED) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      finish();  // [2026-11-11] 弹栈回设置页(选中 System Update); 原 requestGoToSettings 新建设置页选中 Language
      return;
    }
    return;
  }

  // Confirm 键: 按状态分流。
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    if (state_ == State::RETRY) {
      if (failIsDownload_) {
        // [2026-09-05 修复] 下载失败的 Retry 必须重新下载, 原来错走 startFetch(重新查询接口)
        //   → 用户点 Retry 后回到 HAS_UPDATE 还得再按一次 Confirm 才会下载。
        //   startDownload → downloadToFileResume 内部 fileSize() 重算 have + seek(have),
        //   从 SD 上 partial 文件的断点续传, 不从头来。
        //   [2026-09-05] 先走 PREPARING 过渡: 刷出 "Updating..." 再启动, 避免看似卡住。
        beginPrepare(false);
        return;
      }
      // 查询失败: startFetch 内部会先判 Wi-Fi(未连则 connectSavedWifiBlocking), 已连则重新访问接口。
      startFetch();
      return;
    }
    if (state_ == State::HAS_UPDATE) {
      // [2026-09-05] 不直接 startDownload(): 先切 PREPARING 刷出 "Updating...", 900ms 后
      //   由 loop 启动下载(data.url)。否则准备阶段(射频/DNS/握手)数秒内屏幕无反馈 → 像卡住。
      beginPrepare(false);
      return;
    }
    // LATEST / DOWNLOAD_DONE: Confirm 无意义, 仅 Back 退出。
  }
}

// ===========================================================================
// 渲染
// ===========================================================================

// [2026-12-03 UI v8·路线 A] stripHtml() 已删除: message 不再解析/渲染, 无去标签需求(见 .h)。

// 【作用】按词换行(超长单词硬断), 适配 maxW 居中显示。
// 【入参】text —— 原文; maxW —— 最大像素宽; fontId —— 字体 id(决定字符宽);
//         style —— 量宽所用字重(2026-09-05 新增: 原固定 REGULAR, 对 BOLD 标题低估字宽
//         导致换行后仍超宽被裁, 见 RETRY 态 "Could not reach the update server." 两侧被裁)。
// 【返回值】std::vector<std::string> —— 逐行文本(已按词断好)。
std::vector<std::string> SystemUpdateActivity::wrapText(const std::string& text, int maxW, int fontId,
                                                        EpdFontFamily::Style style) const {
  std::vector<std::string> lines;
  std::string cur;
  size_t i = 0;
  const size_t n = text.size();
  while (i < n) {
    // 跳过空白
    while (i < n && (text[i] == ' ' || text[i] == '\n' || text[i] == '\t')) ++i;
    if (i >= n) break;
    // 取一个词
    size_t j = i;
    while (j < n && text[j] != ' ' && text[j] != '\n' && text[j] != '\t') ++j;
    std::string word = text.substr(i, j - i);
    i = j;

    // 单词本身超过行宽 → 硬断成多块
    if (renderer.getTextWidth(fontId, word.c_str(), style) > maxW) {
      if (!cur.empty()) {
        lines.push_back(cur);
        cur.clear();
      }
      std::string chunk;
      for (char c : word) {
        std::string test = chunk + c;
        if (renderer.getTextWidth(fontId, test.c_str(), style) > maxW && !chunk.empty()) {
          lines.push_back(chunk);
          chunk.clear();
        }
        chunk += c;
      }
      cur = chunk;  // 余下部分作为下一行起点
      continue;
    }

    // 普通词: 试着接上行
    std::string test = cur.empty() ? word : cur + " " + word;
    if (renderer.getTextWidth(fontId, test.c_str(), style) > maxW) {
      lines.push_back(cur);
      cur = word;
    } else {
      cur = test;
    }
  }
  if (!cur.empty()) lines.push_back(cur);
  if (lines.empty()) lines.push_back("");
  return lines;
}

int SystemUpdateActivity::drawVersionRow(int centerX, int topY) const {
  const int verFont = NOTOSANS_16_FONT_ID;
  const std::string newVer = (ctx_ && !ctx_->version.empty()) ? ctx_->version : std::string("?");
  const char* curVer = CROSSPOINT_VERSION;
  const int lineH = renderer.getLineHeight(verFont);
  constexpr int kPillPadH = 12;   // 胶囊高 = 行高 + 上下呼吸边(上 6 下 6)
  const int pillH = lineH + kPillPadH;
  constexpr int kPillPadW = 18;   // 胶囊左右内边距
  constexpr int kGap = 14;        // 相邻元素间距
  constexpr int kArrowW = 22;     // 箭头总宽(线 14 + 三角头 8)
  const int wCur = renderer.getTextWidth(verFont, curVer, EpdFontFamily::BOLD);
  const int wNew = renderer.getTextWidth(verFont, newVer.c_str(), EpdFontFamily::BOLD);
  const int pillW = wNew + kPillPadW;
  const int totalW = wCur + kGap + kArrowW + kGap + pillW;
  const int x = centerX - totalW / 2;
  // 行盒顶 = 胶囊顶 + 上呼吸边: 两段文字与胶囊内文字共用同一行盒, 垂直自然对齐
  const int textY = topY + kPillPadH / 2;
  renderer.drawText(verFont, x, textY, curVer, true, EpdFontFamily::BOLD);
  // 几何箭头: 横线 + 实心三角头, 垂直中心对齐行盒中心
  const int arrowX = x + wCur + kGap;
  const int cy = topY + pillH / 2;
  renderer.drawLine(arrowX, cy, arrowX + (kArrowW - 8), cy, 2, true);
  const int headX = arrowX + (kArrowW - 8);
  const int pxs[] = {headX, headX, headX + 8};
  const int pys[] = {cy - 5, cy + 5, cy};
  renderer.fillPolygon(pxs, pys, 3, true);
  // 黑胶囊 + 反白新版本号
  // [2026-12-02 UI v7 真机反馈①] 直角黑块 → 圆角胶囊(R8), 与说明卡片圆角一致
  const int pillX = arrowX + kArrowW + kGap;
  renderer.fillRoundedRect(pillX, topY, pillW, pillH, /*radius=*/8, Color::Black);
  renderer.drawText(verFont, pillX + kPillPadW / 2, textY, newVer.c_str(), false, EpdFontFamily::BOLD);
  return topY + pillH;
}

// [2026-12-02 UI v8b 路线A] HAS_UPDATE 态中间内容整体重做: 接口 data.message 不再解析/展示
//   (背景: 中文 message 曾把 largest 压到 3.9KB 触发字形 DROP 豆腐, 用户拍板"只加载内置
//   flash 字体", 进而定案 message 整个不显示)。改为两张固定卡片 —— 全部内容 = 接口 ASCII
//   字段(releaseDate / fwFile / platform) + i18n 三语固定文案, 字形全部在 flash(拉丁多字号
//   + 烘焙 CJK 14pt), 零 SdCardFont DRAM arena 开销。
// [2026-12-02 UI v6] "更新信息"卡片: 键-值行 —— 左标签常规 / 右值加粗右对齐。
// [2026-12-03 UI v8c 真机反馈] 发布日期解析失败(空)时整行不显示(不再 "-" 占位),
//   行数动态 2~3, 卡片高度随之收缩。
// 【入参】centerX —— 屏幕水平中心 x; topY —— 卡片顶部 y; maxW —— 卡片外宽(已按屏宽钳制)。
// 【返回值】int —— 卡片底部 y(供下一张卡片续排)。
int SystemUpdateActivity::drawUpdateInfoCard(int centerX, int topY, int maxW) const {
  constexpr int kPadX = 20;       // 卡内左右边距
  constexpr int kPadTop = 12;     // 卡内上边距(标题行之上)
  constexpr int kPadBottom = 12;  // 卡内下边距(末行之下)
  constexpr int kRowGap = 8;      // 行间额外间隙

  const int titleFont = kUiTitleFontId;     // 统一标题槽 14pt Bold(卡片标题)
  const int rowFont = NOTOSANS_14_FONT_ID;  // 行文字: 拉丁→Flash14, CJK→flash 烘焙 14pt
  const int titleLineH = renderer.getLineHeight(titleFont);
  const int rowLineH = renderer.getLineHeight(rowFont);

  // 锁内拷贝三个字段(worker 写 / UI 读, 遵守 UpdateCtx.mtx 约定)
  std::string releaseDate, fwFile, platform;
  if (ctx_) {
    std::lock_guard<std::mutex> lk(ctx_->mtx);
    releaseDate = ctx_->releaseDate;
    fwFile = ctx_->fwFile;
    platform = ctx_->platform;
  }

  // 下载版本映射: data.platform -> 国内版/国外版(2026-12-02 用户拍板); 未知串原样展示
  const char* region = platform.empty() ? "-" : platform.c_str();
  if (platform == "device1") {
    region = tr(STR_UPDATE_REGION_CN);
  } else if (platform == "device0") {
    region = tr(STR_UPDATE_REGION_GLOBAL);
  }

  struct InfoRow {
    const char* label;
    const char* value;
  };
  // [2026-12-03 UI v8c] 行数动态: releaseDate 解析失败(空)时跳过"发布日期"整行(用户指令
  //   "解析不出就不要显示"), 不再 "-" 占位; 其余两行恒显示。
  std::vector<InfoRow> rows;
  if (!releaseDate.empty()) {
    rows.push_back({tr(STR_UPDATE_RELEASED_DATE), releaseDate.c_str()});
  }
  rows.push_back({tr(STR_UPDATE_FW_FILE), fwFile.empty() ? "-" : fwFile.c_str()});
  rows.push_back({tr(STR_UPDATE_DL_SOURCE), region});

  // 卡片框架(圆角 8, 1px 线), 高度按实际行数收缩(v8c: 2~3 行自适应)
  const int innerW = maxW - 2 * kPadX;
  const int titleY = topY + kPadTop;
  const int ruleY = titleY + titleLineH + 6;      // 标题行下方发丝分隔线
  const int firstRowY = ruleY + 10;               // 发丝线到首行的间距
  const int rowCount = static_cast<int>(rows.size());
  const int cardH = kPadTop + titleLineH + 6 + 1 + 10 + rowCount * rowLineH +
                    (rowCount - 1) * kRowGap + kPadBottom;
  const int cardX = centerX - maxW / 2;
  renderer.drawRoundedRect(cardX, topY, maxW, cardH, /*lineWidth=*/1, /*radius=*/8, true);

  // 卡片标题(统一标题槽, 卡内水平居中) + 发丝分隔线
  const char* cardTitle = tr(STR_UPDATE_INFO_TITLE);
  const int titleW = renderer.getTextWidth(titleFont, cardTitle, EpdFontFamily::BOLD);
  renderer.drawText(titleFont, cardX + (maxW - titleW) / 2, titleY, cardTitle, true,
                    EpdFontFamily::BOLD);
  renderer.drawLine(cardX + kPadX, ruleY, cardX + maxW - kPadX, ruleY, 1, true);

  // 键-值行: 标签左对齐常规 / 值右对齐加粗; 值超宽按 UTF-8 边界逐字回退截断补 "..."
  int ly = firstRowY;
  for (const auto& r : rows) {
    renderer.drawText(rowFont, cardX + kPadX, ly, r.label, true);
    const int labelW = renderer.getTextWidth(rowFont, r.label);
    const int maxValW = innerW - labelW - 12;  // 值与标签最小间距 12
    std::string val = r.value;
    bool cut = false;
    while (!val.empty() &&
           renderer.getTextWidth(rowFont, val.c_str(), EpdFontFamily::BOLD) > maxValW) {
      cut = true;
      // UTF-8 安全逐字回退: 尾部续字节(0b10xxxxxx) + 被截断的多字节首字节一起去
      while (!val.empty() && (static_cast<unsigned char>(val.back()) & 0xC0) == 0x80) {
        val.pop_back();
      }
      if (!val.empty()) {
        val.pop_back();
      }
    }
    if (cut) {
      val += "...";
    }
    const int valW = renderer.getTextWidth(rowFont, val.c_str(), EpdFontFamily::BOLD);
    renderer.drawText(rowFont, cardX + maxW - kPadX - valW, ly, val.c_str(), true,
                      EpdFontFamily::BOLD);
    ly += rowLineH + kRowGap;
  }
  return topY + cardH;
}

// [2026-12-02 UI v8b 路线A] "更新须知"卡片: 三条 i18n 固定文案(电源/耗时/自动重启),
//   方点 + 左对齐文字, 文案过长自动折行(wrapText 兜底, 固定三语实测 1~2 行)。
// 【入参】同 drawUpdateInfoCard。【返回值】int —— 卡片底部 y。
int SystemUpdateActivity::drawNotesCard(int centerX, int topY, int maxW) const {
  constexpr int kPadX = 20;       // 卡内左右边距
  constexpr int kPadTop = 12;     // 卡内上边距(标题行之上)
  constexpr int kPadBottom = 12;  // 卡内下边距(末行之下)
  constexpr int kRowGap = 8;      // 条目间额外间隙
  constexpr int kLineGap = 4;     // 同一条目折行间额外间隙
  constexpr int kDotSize = 3;     // 项目符号方块边长
  constexpr int kDotTextGap = 8;  // 符号与文字间距

  const int titleFont = kUiTitleFontId;      // 统一标题槽 14pt Bold(卡片标题)
  const int noteFont = NOTOSANS_14_FONT_ID;  // 条目文字: 拉丁→Flash14, CJK→flash 烘焙 14pt
  const int titleLineH = renderer.getLineHeight(titleFont);
  const int noteLineH = renderer.getLineHeight(noteFont);

  // 三条固定须知(全走 i18n 三语, 字形均在 flash 烘焙集内, 零动态内容)
  const char* notes[3] = {
      tr(STR_UPDATE_NOTE_POWER),
      tr(STR_UPDATE_NOTE_TIME),
      tr(STR_UPDATE_NOTE_REBOOT),
  };

  // 每条按需折行, 并累计正文总高(含条目内折行间隙)
  const int innerW = maxW - 2 * kPadX;
  const int textW = innerW - kDotSize - kDotTextGap;
  std::vector<std::vector<std::string>> noteLines;
  int bodyH = 0;
  for (const char* n : notes) {
    std::vector<std::string> ls = wrapText(n, textW, noteFont, EpdFontFamily::REGULAR);
    if (ls.empty()) {
      ls.push_back("");
    }
    bodyH += static_cast<int>(ls.size()) * noteLineH +
             (static_cast<int>(ls.size()) - 1) * kLineGap;
    noteLines.push_back(std::move(ls));
  }
  const int gapsH = (static_cast<int>(noteLines.size()) - 1) * kRowGap;  // 条目间隙

  // 卡片框架(圆角 8, 1px 线), 高度按实际折行结果自适应
  const int titleY = topY + kPadTop;
  const int ruleY = titleY + titleLineH + 6;
  const int cardH = kPadTop + titleLineH + 6 + 1 + 10 + bodyH + gapsH + kPadBottom;
  const int cardX = centerX - maxW / 2;
  renderer.drawRoundedRect(cardX, topY, maxW, cardH, /*lineWidth=*/1, /*radius=*/8, true);

  // 卡片标题(统一标题槽, 卡内水平居中) + 发丝分隔线
  const char* cardTitle = tr(STR_UPDATE_NOTES_TITLE);
  const int titleW = renderer.getTextWidth(titleFont, cardTitle, EpdFontFamily::BOLD);
  renderer.drawText(titleFont, cardX + (maxW - titleW) / 2, titleY, cardTitle, true,
                    EpdFontFamily::BOLD);
  renderer.drawLine(cardX + kPadX, ruleY, cardX + maxW - kPadX, ruleY, 1, true);

  // 条目: 3x3 方点 + 文字(左对齐), 折行后续行与首行文字对齐(点只在首行)
  int ly = ruleY + 10;
  for (const auto& ls : noteLines) {
    renderer.fillRect(cardX + kPadX, ly + (noteLineH - kDotSize) / 2, kDotSize, kDotSize, true);
    int ty = ly;
    for (const auto& ln : ls) {
      renderer.drawText(noteFont, cardX + kPadX + kDotSize + kDotTextGap, ty, ln.c_str(), true);
      ty += noteLineH + kLineGap;
    }
    ly += static_cast<int>(ls.size()) * noteLineH +
          (static_cast<int>(ls.size()) - 1) * kLineGap + kRowGap;
  }
  return topY + cardH;
}

// [2026-11-10 移除] wifiStatusLine()(顶部 "Connected: <SSID>" / "Not Connected" 状态行的
//   运行时拼串函数)已随用户指令取消 —— 顶部不再展示 Wi-Fi 连接状态, 函数整体删除。
//   连带的死代码(ctx_->wifiWasConnected/connectedSSID 缓存及其写入/清零)也已一并清除。

// 【作用】判断当前 Wi-Fi 是否已连网(连上且拿到有效 IP)。作为"是否可触发查询"的判据。
// 【入参】无。【返回值】bool —— true=已连网(可发起查询)。
bool SystemUpdateActivity::isNetworkReady() const {
  return (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0));
}

// [2026-12-03 UI v8e 用户确认设计图] HAS_UPDATE/DOWNLOADING/DOWNLOAD_DONE/APPLYING 四态共用的
//   页面骨架: "发现新版本"标题 + 版本胶囊行 + 更新信息卡 + 更新须知卡 —— 确认界面即下载界面,
//   底部提示区随状态切换, 不再跳画面(替换旧"图标+版本卡+5 档条"独立布局)。
// 【入参】centerX —— 屏幕水平中心 x; bodyTop —— 内容区顶部 y;
//         gap —— 两卡纵向间距(竖屏 18 / 屏矮(横屏)压到 10 —— 用户指令"空间不够把前面的
//         间距调细一点", 保证底部块不与卡片重叠)。
// 【返回值】int —— 须知卡底部 y(供调用方在其下布置底部状态区)。
int SystemUpdateActivity::drawUpdatePageBody(int centerX, int bodyTop, int gap) const {
  const int pageWidth = renderer.getScreenWidth();
  const int cardW = (pageWidth - 80 < 480) ? (pageWidth - 80) : 480;
  const int titleLineH = renderer.getLineHeight(kUiTitleFontId);

  // "发现新版本"标题(统一标题槽 14pt Bold, 居中)
  renderer.drawCenteredText(kUiTitleFontId, bodyTop + 10, tr(STR_UPDATE_NEW_VER), true,
                            EpdFontFamily::BOLD);
  // 版本对比行(Flash 16pt Bold 胶囊行)
  const int rowY = bodyTop + 10 + titleLineH + 12;
  const int rowBottom = drawVersionRow(centerX, rowY);
  // 两张固定卡片依次续排(间距 gap)
  const int infoBottom = drawUpdateInfoCard(centerX, rowBottom + gap, cardW);
  return drawNotesCard(centerX, infoBottom + gap, cardW);
}

// [2026-12-03 UI v8e] 下载/刷写进行中的底部进度块(替换旧 5 档分段条):
//   状态标签("下载中"/"刷写中")居中在条上方; 条与百分比同一行 —— 条左对齐卡片左缘,
//   百分比固定在右侧独立区, 数字跳动不挤压条身。整块锚定底部按键提示条上方:
//   条行底距提示条顶 5px, 标签行底距条顶 6px。
// 【入参】centerX —— 屏幕水平中心 x; hintsTop —— 底部按键提示条顶部 y;
//         pct —— 屏显百分比(loop 节流后的步进值, 非实时); label —— 状态词(i18n);
//         cardW —— 与上方卡片对齐的总宽(条+百分比合计宽度)。
void SystemUpdateActivity::drawProgressBlock(int centerX, int hintsTop, int pct,
                                             const char* label, int cardW) const {
  constexpr int kBarH = 13;    // 条高
  constexpr int kBarPad = 3;   // 填充与外框的内边距
  const int pctFont = kUiTitleFontId;  // 标签/百分比走统一标题槽 14pt Bold(百分比纯 ASCII)
  const int pctLineH = renderer.getLineHeight(pctFont);

  // 自下而上锚定: 条行底 = hintsTop - 5; 标签行盒顶 = 条顶 - 6 - 行高
  const int barY = hintsTop - 5 - kBarH;
  const int labelY = barY - 6 - pctLineH;

  // 条与百分比同行: 百分比区宽 = "100%" 量宽(各数值等宽级), 条占剩余宽
  const int pctW = renderer.getTextWidth(pctFont, "100%", EpdFontFamily::BOLD);
  const int barW = cardW - pctW - 16;
  const int barX = centerX - cardW / 2;
  const int pctX = barX + cardW - pctW;

  // 状态标签(14pt Bold, 居中于整块)
  const int labelW = renderer.getTextWidth(pctFont, label, EpdFontFamily::BOLD);
  renderer.drawText(pctFont, centerX - labelW / 2, labelY, label, true, EpdFontFamily::BOLD);

  // 条外框(圆角 6, 1px) + 圆角实心填充(宽按 pct, 0% 不画)
  renderer.drawRoundedRect(barX, barY, barW, kBarH, /*lineWidth=*/1, /*radius=*/6, true);
  const int fillW = (barW - 2 * kBarPad) * pct / 100;
  if (fillW > 0) {
    renderer.fillRoundedRect(barX + kBarPad, barY + kBarPad, fillW, kBarH - 2 * kBarPad,
                             /*radius=*/3, Color::Black);
  }

  // 百分比(与条同一行, 行盒相对条垂直居中)
  const std::string pctStr = std::to_string(pct) + "%";
  renderer.drawText(pctFont, pctX, barY - (pctLineH - kBarH) / 2, pctStr.c_str(), true,
                    EpdFontFamily::BOLD);
}

void SystemUpdateActivity::render(RenderLock&&) {
  // [2026-09-12 移植 CloudBookDownloadActivity] 进入渲染即关闸(uiPhase=1): 随后的 displayBuffer 会按需(重)分配
  //   _prevFb(~52KB), 与在途 TLS 握手交错会把 largest 打散(wolfSSL -112/-342)。worker 的 waitPrevFbReleased
  //   见 uiPhase=1 会等待, 直到本函数末尾置回 0(堆已释放窗口)才放手握手。
  if (ctx_) ctx_->uiPhase.store(1);

  renderer.clearScreen();

  const int pageWidth = renderer.getScreenWidth();
  // [2026-12-02 UI v7] HAS_UPDATE 态"下载更新?"固定挂底部提示条上方, 需要屏高定位
  const int pageHeight = renderer.getScreenHeight();
  const int centerX = pageWidth / 2;
  const auto& theme = UITheme::getInstance();
  const auto metrics = theme.getMetrics();

  // ── 标题栏(参考 SettingsActivity: GUI.drawHeader 画标题+版本+底部分隔线) ──
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_SYSTEM_UPDATE));

  // [2026-11-10 移除] 原"顶部状态行"(wifiStatusLine() 绘制 "Connected: <SSID>" /
  //   "Not Connected", statusY = header 下方)已随用户指令取消, 相关绘制/签名比较一并删除。

  // ── 内容区: 四态共用骨架(标题+版本行+两卡) + 底部状态区(提示词/进度块) ──
  //   字号阶梯(比旧的 UI_10 全部上提): 标题=kUiTitleFontId(统一标题槽, 默认 NOTOSANS_14)
  //   BOLD, 版本号=NANOSANS_14 BOLD, 正文/问题行=UI_12。用大字号 + 卡片填充原本大片空白。
  //   [2026-11-26 用户指令"标题字号用同一个保存"] 本页所有标题统一引用 kUiTitleFontId。
  const int titleFont = kUiTitleFontId;
  const int bodyFont = UI_12_FONT_ID;
  const int lineH = renderer.getLineHeight(bodyFont);
  const int bodyTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;  // [2026-11-10] 状态行删除后自 header 下方直起(原 statusY+40)

  // 各状态在 bodyTop 基础上纵向排布; 用 lambda 画居中文本(textX=centerX 居中)。
  // 粗体/字重由 style 参数决定, 故不单设 bold 参数(避免 -Wunused-parameter)。
  auto centeredText = [&](int font, int y, const char* text, EpdFontFamily::Style style) {
    const int w = renderer.getTextWidth(font, text, style);
    renderer.drawText(font, centerX - w / 2, y, text, true, style);
  };

  if (state_ == State::WAIT_NETWORK) {
    centeredText(bodyFont, bodyTop + 30, tr(STR_UPDATE_WAITING_WIFI), EpdFontFamily::REGULAR);
    centeredText(bodyFont, bodyTop + 30 + lineH + 12, tr(STR_UPDATE_NEED_NETWORK),
                 EpdFontFamily::REGULAR);
  } else if (state_ == State::LOADING) {
    centeredText(titleFont, bodyTop + 40, tr(STR_UPDATE_CHECKING), EpdFontFamily::BOLD);
  } else if (state_ == State::HAS_UPDATE || state_ == State::DOWNLOADING ||
             state_ == State::DOWNLOAD_DONE || state_ == State::APPLYING) {
    // [2026-12-03 UI v8e 用户确认设计图] 确认界面即下载/刷写界面: 四态共用同一页面骨架
    //   ("发现新版本"+版本胶囊行+两卡, 见 drawUpdatePageBody), 只有底部提示区随状态变化,
    //   不再跳画面(替换旧"图标+版本卡+5 档条"独立布局):
    //   HAS_UPDATE    —— "下载更新?" + 短下划线(按确认开始下载);
    //   DOWNLOADING   —— "下载中" + 连续圆角进度条与百分比同行(10% 步进重绘);
    //   DOWNLOAD_DONE —— "固件下载完成"原位替换进度块(提示条 Confirm="立即更新" 开始刷写);
    //   APPLYING      —— "刷写中" + 同款进度条(applyPct, 10% 步进)。
    // 【间距取舍(用户指令"空间不够把前面的间距调细")】两卡间距竖屏 18, 屏矮(横屏)压到 10;
    //   底部块固定锚在提示条上方, 不与卡片重叠。
    const int gap = (pageHeight < 600) ? 10 : 18;
    drawUpdatePageBody(centerX, bodyTop, gap);
    if (state_ == State::HAS_UPDATE) {
      // "下载更新?"纵向锚点: 下划线距提示条顶 10px, 提示词行盒 = 下划线上方 5px - 行高
      const int promptLineH = renderer.getLineHeight(titleFont);
      const int hintsTop = pageHeight - metrics.buttonHintsHeight;
      const int underlineY = hintsTop - 10;
      const int promptY = underlineY - 5 - promptLineH;
      const char* prompt = tr(STR_UPDATE_DOWNLOAD_PROMPT);
      centeredText(titleFont, promptY, prompt, EpdFontFamily::BOLD);
      // 短下划线强调(设计稿 v6 元素): 与文字同宽, 2px
      const int pw = renderer.getTextWidth(titleFont, prompt, EpdFontFamily::BOLD);
      renderer.drawLine(centerX - pw / 2, underlineY, centerX + pw / 2, underlineY, 2, true);
    } else if (state_ == State::DOWNLOADING || state_ == State::APPLYING) {
      // 进行中: 状态标签 + 条/百分比块, 锚提示条上方; 显示 loop 节流后的步进值
      const int hintsTop = pageHeight - metrics.buttonHintsHeight;
      const bool downloading = (state_ == State::DOWNLOADING);
      const int shownPct = (downloading ? lastStage_ : lastApplyStage_) * kPctStep;
      drawProgressBlock(centerX, hintsTop, shownPct,
                        downloading ? tr(STR_UPDATE_DOWNLOADING) : tr(STR_UPDATE_INSTALL),
                        (pageWidth - 80 < 480) ? (pageWidth - 80) : 480);
    } else {
      // DOWNLOAD_DONE: 进度块原位替换为"固件下载完成"(14pt Bold, 同一锚区, 不跳画面)
      const int hintsTop = pageHeight - metrics.buttonHintsHeight;
      const int lineH = renderer.getLineHeight(titleFont);
      renderer.drawCenteredText(kUiTitleFontId, hintsTop - 10 - lineH,
                                tr(STR_UPDATE_FW_DOWNLOADED), true, EpdFontFamily::BOLD);
    }
  } else if (state_ == State::LATEST) {
    centeredText(titleFont, bodyTop + 40, tr(STR_UPDATE_LATEST), EpdFontFamily::BOLD);
    centeredText(titleFont, bodyTop + 40 + renderer.getLineHeight(titleFont) + 10, CROSSPOINT_VERSION,
                 EpdFontFamily::BOLD);
  } else if (state_ == State::RETRY) {
    // [2026-09-05 修复] 标题不再直接单行画: "Could not reach the update server." 在 16pt BOLD 下
    //   实测 577px > 竖屏可用宽(552 - 两侧边距) → 两侧被裁。改走 wrapText(带 BOLD 样式量宽),
    //   超宽自动折行居中, 横竖屏都安全。
    //   [2026-09-05] 同时按失败来源区分文案: 下载失败 ≠ 连不上服务器。
    //   [2026-11-09 SD 读写失败细分] 下载失败再细分: FILE_ERROR(本地写盘失败, 典型 = 静默重启回
    //     设置后 SD 未挂载)显示"关机重新拔插 SD 卡再重试"专用文案; 其余下载失败(HTTP_ERROR 网络
    //     中断)保持原"按确认继续"断点续传文案。读 downloadFileError(atomic)无需持锁。
    const bool sdFileError = failIsDownload_ && ctx_->downloadFileError.load();
    const char* title = ctx_->wifiNotConnected ? tr(STR_UPDATE_WIFI_OFF)
                        : (sdFileError ? tr(STR_UPDATE_SD_FAIL)
                           : (failIsDownload_ ? tr(STR_UPDATE_DOWNLOAD_FAIL) : tr(STR_UPDATE_REACH_FAIL)));
    const char* sub = ctx_->wifiNotConnected ? tr(STR_UPDATE_PRESS_CONNECT_RETRY)
                      : (sdFileError ? tr(STR_UPDATE_PRESS_SD_REINSERT)
                         : (failIsDownload_ ? tr(STR_UPDATE_PRESS_RESUME) : tr(STR_UPDATE_PRESS_RETRY)));
    const int maxW = pageWidth - 2 * (metrics.contentSidePadding + 8);  // 与正文同款可用宽
    const int titleLineH = renderer.getLineHeight(titleFont);
    int ty = bodyTop + 40;
    for (const auto& ln : wrapText(title, maxW, titleFont, EpdFontFamily::BOLD)) {
      centeredText(titleFont, ty, ln.c_str(), EpdFontFamily::BOLD);
      ty += titleLineH + 6;
    }
    centeredText(bodyFont, ty + 10, sub, EpdFontFamily::REGULAR);
  } else if (state_ == State::PREPARING) {
    // [2026-09-05] 确认更新后的过渡提示: 大字 + 副行居中, 与 LOADING 同款排版。
    //   作用: 让用户确认"按键已被接收、正在动", 掩盖随后下载/刷写的准备期静默。
    centeredText(titleFont, bodyTop + 40, tr(STR_UPDATING), EpdFontFamily::BOLD);
    centeredText(bodyFont, bodyTop + 40 + renderer.getLineHeight(titleFont) + 16, tr(STR_UPDATE_PLEASE_WAIT),
                 EpdFontFamily::REGULAR);
  } else if (state_ == State::APPLY_DONE) {
    centeredText(titleFont, bodyTop + 40, tr(STR_UPDATE_COMPLETE), EpdFontFamily::BOLD);
    centeredText(bodyFont, bodyTop + 40 + renderer.getLineHeight(titleFont) + 16, tr(STR_RESTARTING_HINT),
                 EpdFontFamily::REGULAR);
  } else if (state_ == State::APPLY_FAILED) {
    centeredText(titleFont, bodyTop + 40, tr(STR_UPDATE_FAILED), EpdFontFamily::BOLD);
    centeredText(bodyFont, bodyTop + 40 + renderer.getLineHeight(titleFont) + 16, tr(STR_UPDATE_PRESS_BACK_EXIT),
                 EpdFontFamily::REGULAR);
  }

  // ── 底部按钮提示: 返回 / 确认 ──
  // 确认按钮标签随状态变化: HAS_UPDATE="Confirm", RETRY="Retry", DOWNLOAD_DONE="Update now",
  // 其它(下载中/刷写中/已最新)无确认动作故留空。
  std::string confirmLabel;
  if (state_ == State::HAS_UPDATE)
    confirmLabel = tr(STR_CONFIRM);
  else if (state_ == State::RETRY)
    confirmLabel = tr(STR_RETRY);
  else if (state_ == State::DOWNLOAD_DONE)
    confirmLabel = tr(STR_UPDATE_NOW);  // 下载完成弹框: Confirm=立刻刷写
  // DOWNLOAD_DONE 的返回键标 "Later"(意为暂不更新), PREPARING 期间按键已失效故留空,
  // 其余状态标 "Back"。
  const char* backLabel = (state_ == State::DOWNLOAD_DONE) ? tr(STR_UPDATE_LATER)
                          : (state_ == State::PREPARING)   ? ""
                                                           : tr(STR_BACK);
  const auto labels = mappedInput.mapLabels(backLabel, confirmLabel.c_str(), "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  // [2026-10-14 修复] e-ink 默认 FAST_REFRESH 走 DU 差分刷: 部分面板不会把"旧黑像素"刷白,
  //   状态 / 顶部状态行 / 失败文案切换的瞬间, 同 Y 旧黑字会残留并叠加在新字上 —— 即用户反馈的
  //   "某些机器中间文字重叠"。内容签名(状态 + Wi-Fi 状态行 + RETRY 文案分支)任一变化时
  //   走一次全清预约(仅消费一次)对齐面板, 内容不变仍走 DU 不闪屏。
  //   [2026-10-22 白刷 v2.1] 全清改走 forceSoftClearNext(): 过渡整屏白闪 ~600ms 不黑闪
  //   (驱动 LUT_SOFT = LUT_GC 5 字节差), 与 CloudBookDownloadActivity/PhonePushActivity 一致。
  //   [2026-11-06 白刷→黑刷] forceSoftClearNext()(白闪)改 forceFullClearNext()(LUT_GC 黑闪):
  //   用户指令"所有触发白刷的操作都改成黑刷"。内容变化时全清对齐面板防旧字残留的语义不变,
  //   仅过渡形态白闪→黑闪; 内容不变仍走 DU 差分不闪屏。
  //   [2026-11-09 黑基下跳过全清] 黑基准差分模式下本预约是多余的, 且是"升级页黑刷好几次"的
  //   主来源(每次状态切换 LOADING→HAS_UPDATE→PREPARING→DOWNLOADING→RETRY 都 GC 黑闪 ~880ms)。
  //   为什么黑基下可以跳过: 普通 DU 的文字重叠根因是"台账=上一帧+面板对旧黑像素不忠"——旧黑字
  //   在新帧变白时差分判"白→白"不驱动, 残留; 黑基的台账恒为全黑, 每帧每像素都与"黑"对比:
  //   新帧为白的像素(含旧字消失处)必走 BW 组 19 帧满强度白驱 → 残留被结构性清掉;
  //   新帧为黑的像素走 BB 14 帧黑驱拉实。驱动决策不依赖物理现状, 文字重叠在黑基下不存在。
  //   签名(lastRendered*)照常维护, 仅不再预约全清; 非 0x10 强驱的"清屏帧"(forceFullClearNext
  //   语义)在黑基会话内不再产生, 退出页时 onExit 的恢复全清(L214)不受影响。
  const bool suContentChanged =
      (state_ != lastRenderedState_) ||
      ((ctx_ ? ctx_->wifiNotConnected : false) != lastRenderedWifiNotConn_) ||
      (failIsDownload_ != lastRenderedFailDownload_);
  if (suContentChanged && !display.isBlackBaseMode()) {
    renderer.forceFullClearNext();
  }
  if (suContentChanged) {
    lastRenderedState_ = state_;
    lastRenderedWifiNotConn_ = ctx_ ? ctx_->wifiNotConnected : false;
    lastRenderedFailDownload_ = failIsDownload_;
  }

  renderer.displayBuffer();

  // [2026-09-12 移植 CloudBookDownloadActivity] 渲染完成: 关闭"UI 全刷周期"闸门(uiPhase=0),
  //   并递增 renderDoneSeq_(loop 据此判定"最近一次绘制请求已实际完成", 之后才释放 _prevFb / 放行 worker 握手)。
  if (ctx_) ctx_->uiPhase.store(0);
  renderDoneSeq_.fetch_add(1);
}
