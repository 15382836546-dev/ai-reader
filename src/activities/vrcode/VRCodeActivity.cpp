#include "VRCodeActivity.h"

#include <ArduinoJson.h>  // deserializeJson / JsonDocument：解析手机下发的报文
#include <GfxRenderer.h>
#include <I18n.h>
// [2026-10-20] 供本文件内 static 函数(如 startBleStack)访问全局渲染器: 它等价于 Activity 持有的 renderer 成员引用,
//   都是 main.cpp:143 定义的 GfxRenderer renderer(display) 这同一个对象。跨文件引用方式与
//   CrossPointWebServer.cpp:152 的 extern 声明一致。成员函数内仍优先用 this->renderer 成员, 二者不冲突。
extern GfxRenderer renderer;
#include <WiFi.h>     // WiFi.mode(WIFI_OFF) / WiFi.getMode()：连网结束/离开页面时关闭射频
#include <pthread.h>  // pthread 相关类型仍保留(worker 本体在 pthread 上下文运行); 启动统一改走 TaskWorker

#include <algorithm>
#include <atomic>  // std::atomic<bool>：防止并发连网
#include <string>

#include "Logging.h"
#include "MappedInputManager.h"
#include "NimBLEAdvertising.h"
#include "NimBLECharacteristic.h"
#include "NimBLEDevice.h"
#include "NimBLEServer.h"
#include "NimBLEService.h"
#include "WifiCredentialStore.h"  // WIFI_STORE(WifiCredentialStore 单例宏)：addCredential/setLastConnectedSsid 落 NVS
#include "components/UITheme.h"
#include "fontIds.h"
#include "I18nKeys.h"
#include "network/TaskWorker.h"  // TaskWorker::instance().submit()：常驻后台线程, 承接所有 pthread 网络任务
#include "network/WifiReconnect.h"  // connectSavedWifiBlocking(ssid,password,tag,timeoutMs)：阻塞连网(参考 PhonePushActivity)
#include "util/DeviceUtils.h"
#include "util/QrUtils.h"
#include <HalDisplay.h>        // 全局 display 对象: releasePrevFrameBuffer()/ensurePrevFrameBuffer()/forceSoftClearNext()/getPrevFrameBuffer()
#include <esp_heap_caps.h>     // heap_caps_get_largest_free_block(): 释放 _prevFb 前后打印【最大连续块】(largest 才是 BLE 建栈 / esp_wifi_init 的真正瓶颈)
#include <esp_bt.h>           // esp_bt_mem_release(ESP_BT_MODE_BLE): stopBluetoothFull 拆栈后回收 BT 控制器 ~64KB DRAM, 供 _prevFb 就地分配
#include "SilentRestart.h"     // silentRestart(): 低堆恢复失败兜底(软重启整理堆碎片, 跳过启动屏直进主页)
                                // vrcodeBleRestartBudgetReset(): BLE 建栈成功后清零"VR BLE 失败重启"预算计数
#include "NvsStore.h"          // NvsStore::instance().setReopenFile(2,""): NimBLE init 失败重启前写入 type=2,
                                // 供 setup() 路由块重启后直接重进本页(与 PhonePush 续开记录同机制)
const char* const TAG = "VRCodeActivity";
// BT_NAME 为命名空间作用域变量(非 VRCodeActivity 成员变量), 具静态存储期=整个程序生命周期,
// 与 VRCodeActivity 实例的构造/析构无关 —— 即使反复进出本 Activity, 其 buffer 始终有效, 不会随 Activity 析构回收。
// 真正崩溃在下方日志行 `*BT_NAME`(把 char 当 %s 的 char* 传入, EXCVADDR=0x38 即首字符 '8' 的 ASCII),
// 而非本变量悬空; 此处持有 std::string 副本仅为语义清晰, 原始 `getSerialNumber().c_str()` 因函数返回 static
// 引用同样安全(见 DeviceUtils.cpp)。
constexpr char SERVICE_UUID[] = "0000FE10-0000-1000-8000-00805F9B34FB";
constexpr char CHARACTERISTIC_UUID[] = "0000FE11-0000-1000-8000-00805F9B34FB";
constexpr int kInstructionMaxLines = 4;
constexpr int kQrMaxSide = 360;
// [e39p1 低内存救急 2026-09-08] VR UI 进入后, 首帧渲染完成 + 本延时再释放 _prevFb(52KB)。
//   取 1500ms: 覆盖首帧上屏(含 DU 差分首次刷新)并留出误退窗口(kEntryGuardMs=400ms)余量, 避免释放与在途渲染竞态。
constexpr unsigned long kReleasePrevFbDelayMs = 1500;
// ──【DTESTMODE 演示/工厂测试模式】────────────────────────────────────────────
// 编译期由 platformio.ini 注入一组宏: -DDTESTMODE=1 -DWifiName=\"SSID\" -DWifiPassword=\"pwd\"。
// 存在 DTESTMODE 时, 进入本页 5 秒后不等手机扫码, 直接用 WifiName/WifiPassword 触发 Wi-Fi 连接流程
// (与手机下发 {"cmd":"wifi","info":{...}} 走完全相同的 startWifiConnectWorker -> wifiConnectWorker 路径:
//  拆 BLE -> connectSavedWifiBlocking 阻塞连网 -> 成功落 NVS -> 配网对话框显示结果)。
// WifiName/WifiPassword 由编译参数注入(用户指定保留这两个参数名), 未注入时给空串兜底,
// 空串时跳过自动连网(防止对空 SSID 发起无意义连接)。
#ifdef DTESTMODE
#ifndef WifiName
#define WifiName ""
#endif
#ifndef WifiPassword
#define WifiPassword ""
#endif
// 进入本页后自动触发连网前的等待时长(用户指定 5s)
constexpr unsigned long kDTestAutoConnectMs = 5000;
// 一次性触发标记: 防止 loop() 每帧重复触发(铁律: 先置位再做事)
static std::atomic<bool> s_dtestTriggered{false};
// 进入本页的时刻(millis()), onEnter 里记录, loop() 据此判断是否满 5s
static unsigned long s_dtestEnterMs = 0;
#endif
// 【防误退·2026-09-04】进入本页后极短窗口内屏蔽"Back/Confirm 抬起沿退出"。
//   进入 VR 用的 Confirm/Back 抬起沿(首页/设置页以 wasReleased(Confirm) 导航进本页)与"返回"判定是同一事件,
//   若释放沿滞后 1~2 帧才发生(手指稍停留/长按进页后松手), 会被本页首帧/次帧 loop 读到 -> 一进即退。
//   屏蔽首帧窗口(人类主动按返回的反应远慢于此窗口), 不影响用户后续主动按返回的退出。本改动仅动输入/退出判定,
//   不触碰蓝牙/Wi-Fi 任何逻辑(配对/连网/广播代码完全不改)。
constexpr unsigned long kEntryGuardMs = 400;
// 进入本页的时刻(millis()), onEnter 里记录, loop() 据此屏蔽进入窗口内的误退。
static unsigned long s_enterMs = 0;
// 前向声明: 下方全局指针 cb 在类定义(见 line 36 起)之前就需要用到类型名,
// 先声明类名, 指针可用不完整类型; 类的完整定义在其后, new/delete 时类型已完整。
class BookCharCallbacks;
static NimBLEServer* srv = nullptr;
static NimBLEService* svc = nullptr;
static NimBLECharacteristic* chr = nullptr;
static BookCharCallbacks* cb = nullptr;
// 防止并发连网: 同时只跑一个 wifi connect worker
static std::atomic<bool> s_wifiBusy{false};
// 本页是否曾与手机建立过连接(订阅过通知): 仅当曾连上过, 才在"蓝牙关闭/手机断开"时于二维码区显示提示,
// 避免进入页面时 Wi-Fi 前置扫描阶段(BT 尚未拉起)被误判为"已关闭"而误报。声明置于 onEnter 之前, 供成员函数可见。
static bool s_btEverConnected = false;

// 防止并发扫描: 同时只跑一个 wifi scan worker
static std::atomic<bool> s_scanBusy{false};
// 扫描结果是否已就绪(供 onSubscribe / onWrite 在手机重连后推送)。写于 scan worker, 读于 NimBLE 任务上下文,
// 用 release/acquire 语义保证 s_scanJson 的写入对读者可见。
static std::atomic<bool> s_scanReady{false};
static std::string s_scanJson;  // 缓存的 Wi-Fi 列表 JSON(写于 scan worker, 读于 NimBLE 任务上下文)
// 列表是否已推送给手机(保证只 notify 一次, 避免每帧重复推送; 手机退订/连网时复位以便重推)
static std::atomic<bool> s_listPushed{false};
// 是否已在等待"手机发来 {"cmd":"wifi"} 请求列表"后下发: 仅当本标志为真时 loop 才兜底推送,
// 确保列表【只因手机显式请求而发】, 不再在 onSubscribe(订阅)时自动推。
static std::atomic<bool> s_pendingWifiReq{false};
// 发送守卫: sendToPhone 切片发送(944B → 5 片 + 4×delay(10) ≈ 40ms+)期间, 只有一个任务能进入真正的发送。
//           无此守卫时, onWrite(NimBLE host 任务)与 loop(Arduino 主任务)会在 s_listPushed 置位前的窗口内并发
//   双发同一份列表(手机收到 2 次)。exchange(true) 抢到 false 的任务获得发送权并把标志置 true,
//   另一个任务读到旧值 true 直接让出, 待发送完成(s_listPushed 置位)后自然不再补发。
static std::atomic<bool> s_sending{false};
// 发送失败节流: 手机尚未订阅导致 notify 返回 false 时, 若 loop 每帧都调 tryPushScanList 会形成重试风暴。
//   记录上次失败时刻, 仅当距上次失败 >= kPushRetryMs 才重试一次, 避免刷屏式空 notify。
static unsigned long s_lastFailMs = 0;
constexpr unsigned long kPushRetryMs = 1000;
// 手机显式结束本页请求: onWrite 收到 {"cmd":"vrfinish"} 时置位, 由主循环 loop()(主任务上下文)检测后调 finish()。
//   不在 onWrite(NimBLE host 任务)里直接 finish(): finish() 操作 activity 栈, 跨任务调用不安全(现有 finish() 也只在
//   loop 调)。
static std::atomic<bool> s_vrFinishRequested{false};
// 配网对话框状态机: 0=等待手机操作(显示二维码页) / 1=正在连接(弹窗"正在配置") / 2=完成(弹窗成功/失败)。
//   由 onWrite 收到 {"cmd":"wifi","info":{...}} 进入 CONNECTING; pthread 连网 worker 完成时置 DONE 并填 s_cfgOk。
//   主循环 loop 检测到状态变化即 requestUpdate() 重绘; render 据此绘制二维码页或居中对话框。
enum { CFG_IDLE = 0, CFG_CONNECTING = 1, CFG_DONE = 2 };
static std::atomic<int> s_cfgState{CFG_IDLE};
static std::atomic<bool> s_cfgOk{false};  // 仅当 s_cfgState==CFG_DONE 时有效: true=连网成功
// 配网目标 SSID: onWrite 收到手机凭据(或 DTESTMODE 注入)时写入, 供 render 拼 "Connecting to \"<SSID>\" Wi-Fi.."。
//   须先于 s_cfgState.store(CFG_CONNECTING) 写入 —— store(release) 前的普通写对主任务 acquire 读到 state 后可见, 无数据竞争。
static std::string s_cfgSsid;
// [2026-10-09] 配网目标密码: 与 s_cfgSsid 同时写入(onWrite 收到手机凭据 / DTESTMODE 注入),
//   供"连接失败 → 确认键重试"时原样复用同一组凭据重新发起连接。
//   (此前只留了 SSID、没留密码, 无法在不重新扫码的情况下重试。)
static std::string s_cfgPassword;
// 前向声明: 见下方 startWifiScanWorker 定义(进入本页时前置扫描 Wi-Fi, 在 pthread 里跑)
static void startWifiScanWorker();
void VRCodeActivity ::onEnter() {
  Activity::onEnter();
  // [导航记录 2026-09-20] 进入本页即记录"最后所在界面 = VRCode 配对页", 供静默重启后恢复。
  //   例如 NimBLE 建栈失败时 startBleStack() 内 silentRestart() 软重启, setup() 路由块读到
  //   navPath==kNavVrCode 即重进本页(与下方 reopnT=2 通道完全同构, 本路径为优先、reopnT=2 保留作兜底)。
  //   index=-1: 本页非列表, 无选中项索引。
  recordNavigation(kNavVrCode, -1);
  s_scanReady.exchange(false);  // 清掉上一轮扫描残留, 避免推送过期列表
  s_scanJson.clear();
  s_scanBusy.exchange(false);
  s_listPushed.exchange(false);                           // 本轮列表尚未推送
  s_pendingWifiReq.exchange(false);                       // 本轮尚未收到手机的列表请求
  s_cfgState.store(CFG_IDLE, std::memory_order_release);  // 本轮尚未进入配网对话框
  s_cfgOk.store(false, std::memory_order_release);
  s_cfgSsid.clear();                                 // 清掉上一轮配网残留的 SSID
  s_cfgPassword.clear();                             // [2026-10-09] 同步清掉上一轮残留的密码
  s_vrFinishRequested.store(false, std::memory_order_release);  // 清掉上一轮残留的结束请求, 避免重进即被 finish
  s_btEverConnected = false;  // 本轮尚未与手机建立连接, 复位"曾连接"标记, 防止误报"蓝牙已关闭"
  // 【改: Wi-Fi 列表搜索前置】进入本页先起 Wi-Fi 扫描(此时 BT 未起, 不争抢 SRAM, 不需拆 BLE);
  //      扫描完成后主循环 loop() 检测到 s_scanReady 才会拉起 BLE 广播, 手机连上订阅即直接拿到列表,
  //      全程无需"拆 BLE→扫 Wi-Fi→等手机重连"的折腾。
  // [2026-10-20 不闪优化·进场黑闪消除] 旧方案A(2026-09-14)在 onEnter【立即】释放 _prevFb【并立即】起扫: 虽满足
  //   "esp_wifi_init 跑在释放之后拿到 52KB" 的 NO_MEM 约束, 但代价是首帧 displayBuffer 因 _prevFb 缺失只能降级
  //   baseless FULL refresh = 整屏 GC 黑闪一次。新方案: 进场【不释放、不起扫】, 让首帧用 ActivityManager 跨切场
  //   保留下来的 _prevFb(上一个界面帧)走差分(LUT_DU, 不黑闪)把二维码画上去; 首帧画完后由 loop() 的
  //   deferPostFirstRender_ 分支【再释放 _prevFb + 起扫】—— 释放仍在 esp_wifi_init(~15ms 后于起扫)之前完成,
  //   故 NO_MEM 约束依旧满足, 同时进场黑闪消除。延迟仅约一帧(~300ms), 不影响配网时序(BLE 本就在扫描完成后才拉起)。
  deferPostFirstRender_ = true;   // loop() 首帧完成后据此释放 _prevFb 并 startWifiScanWorker()
  // 注意: 此处【不】置 prevFbRelMs_, 否则 ping-pong 会在首帧之前就把 _prevFb 释放掉, 黑闪回归。计时由 defer 分支置位。
#ifdef DTESTMODE
  // 【DTESTMODE】记录进入时刻并复位一次性触发标记, 供 loop() 判断"进入本页满 5s 自动连网"。
  s_dtestTriggered.store(false, std::memory_order_release);
  s_dtestEnterMs = millis();
  LOG_INF(TAG, "DTESTMODE: auto Wi-Fi connect in %lums (ssid=%s)", kDTestAutoConnectMs,
          WifiName[0] ? WifiName : "<empty, will skip>");
#endif
  s_enterMs = millis();  // 【防误退】记录进入时刻, loop() 据此屏蔽进入窗口内的"抬起沿退出"
  // [2026-10-20 不闪优化] prevFbRelMs_ 此处【故意不置位】: 让 ping-pong 在首帧之前不会释放 _prevFb(否则首帧又降级 GC 黑闪)。
  //   真正的计时起点由 loop() 的 deferPostFirstRender_ 分支在首帧画完后置位。
  // [2026-10-20 不闪优化] 复位界面内容签名: 保证本次进入 VRCode 时首帧必画(否则上一轮遗留的签名会令首帧被误判为
  //   "内容未变"而跳过, 导致屏上仍残留上一个界面的内容)。_prevFb 释放逻辑不受影响。
  lastRenderedSig_.clear();
  everRendered_ = false;
  requestUpdate();
}
// 文件级静态标记：手机是否订阅了通知（在 BookCharCallbacks::onSubscribe 里翻转）
static bool s_phoneSubscribed = false;

// 阅读器 → 手机的发送辅助函数（文件作用域）
// 作用: 通过 BLE 通知(notify)把字符串发给手机。
//       入参 pCharacteristic: 用于下发 notify 的特征指针(由调用方提供, 统一走同一分包路径); 调用方若没有
//             本地 pCharacteristic(如 loop / worker 上下文), 传文件级全局 chr 即可。
//       返回 bool: true=已成功下发(需手机已订阅本特征的通知), false=无订阅者/未连接(NimBLE 不会真发, 安全)。
//       注意: 不再用 s_phoneSubscribed 做 early-return —— 手机若尚未订阅, notify() 本身会返回 false(无害),
//             静默丢弃反而会让"手机收不到"无从排查; 直接尝试 notify 并靠返回值判断, 失败留待下次重试。
//       分包: 所有 notify(无论来自 onWrite / loop / worker)统一经此函数, 超长消息按 kChunkSize 切片顺序下发,
//             手机端需在本轮请求内累积各分片拼接成完整报文(见文件头协议注释)。
bool sendToPhone(NimBLECharacteristic* pCharacteristic, const std::string& msg) {
  if (!pCharacteristic || !NimBLEDevice::isInitialized()) return false;
  // BLE notify 受 MTU 限制, 单次无法稳定传完超长数据(列表常 > 200B, 而 notify 有效载荷受 MTU 约束)。
  // 超过 kChunkSize 的消息按固定 200 字节切片、顺序 notify; 手机端需在本轮请求内累积各分片、拼接成完整报文后再解析。
  constexpr size_t kChunkSize = 200;
  if (msg.size() <= kChunkSize) {
    bool ok = pCharacteristic->notify(msg);           // 返回值: true=已发(手机已订阅通知), false=无订阅者/未连接
    // LOG_INF(TAG, "sendToPhone: -> %s", msg.c_str());  // [2026-10-12] 注释: 此 log 会打印发往手机的完整 JSON(含 Wi-Fi 列表), 已按要求关闭
    LOG_DBG(TAG, "sendToPhone: notified %uB -> %s", (unsigned)msg.size(), ok ? "OK" : "FAIL");
    return ok;
  }
  const size_t total = (msg.size() + kChunkSize - 1) / kChunkSize;  // 向上取整, 总片数
  bool allOk = true;
  for (size_t i = 0; i < total; ++i) {
    const size_t off = i * kChunkSize;
    const size_t len = std::min(kChunkSize, msg.size() - off);  // 末片可能不足 200B
    const std::string chunk = msg.substr(off, len);             // 取本片字节区间(纯二进制切片, 不附加分片头)
    const bool ok = pCharacteristic->notify(chunk);
    allOk = allOk && ok;
    // LOG_INF(TAG, "sendToPhone[chunk %u/%u]: -> %s", (unsigned)(i + 1), (unsigned)total, chunk.c_str());  // [2026-10-12] 注释: 同上, 避免打印分片 JSON 内容
    LOG_DBG(TAG, "sendToPhone: notified %uB -> %s", (unsigned)len, ok ? "OK" : "FAIL");
    if (i + 1 < total) delay(10);  // 片间短延时, 避免 NimBLE 通知队列溢出丢片(200B/10ms 远低于吞吐上限)
  }
  return allOk;
}

// 作用: 把已缓存的 Wi-Fi 列表推给手机一次(仅在手机已显式请求 {"cmd":"wifi"} 后由 onWrite / loop 调用)。
//       门控: 列表已就绪(s_scanReady) + 尚未成功推送过(s_listPushed) + BLE 已初始化(有连接);
//       满足则 notify, 仅当真正下发成功(返回值 true, 即手机已订阅通知)才置 s_listPushed,
//       失败(手机未订阅)不置位, 留待后续帧重试——避免"订阅晚于请求"时列表永久丢失。
//       注意: 本函数【不再】在 onSubscribe(订阅)时自动调用, 列表只因手机请求而发。
//   【竞态修复】onWrite(NimBLE host 任务)与 loop(Arduino 主任务)都可能并发进入本函数;
//       切片发送窗口长达几十毫秒, 若不做原子守卫, 两任务都会在 s_listPushed 置位前读到 false 并各发一遍 → 双发。
//       故进入发送前先用 s_sending.exchange(true) 抢发送权: 抢到 false 的任务独占发送并把标志置 true,
//       另一个任务读到旧值 true 立即让出(不清除标志), 待发送完成 s_listPushed 置位后不再补发。
//       节流(s_lastFailMs): 仅在距上次失败 >= kPushRetryMs 时才重试, 防止 loop 每帧对未订阅手机的空 notify 风暴。
static void tryPushScanList() {
  if (!s_scanReady.load(std::memory_order_acquire)) return;  // 列表还没扫好
  if (s_listPushed.load(std::memory_order_acquire)) return;  // 已经成功推过了
  if (!NimBLEDevice::isInitialized()) return;                // BLE 没起来, 推不出去
  // 并发守卫: 若已有任务正在发送(切片耗时长), 直接让出, 杜绝双发。
  //   exchange(true) 把 s_sending 置 true 并返回旧值; 旧值为 true 说明别人正在发, 本任务退出且不清除标志。
  if (s_sending.exchange(true, std::memory_order_acq_rel)) return;
  // 节流: 上次失败未超过 kPushRetryMs(且确有失败)时跳过, 避免 loop 每帧重发风暴。
  const unsigned long now = millis();
  if (s_lastFailMs != 0 && (now - s_lastFailMs) < kPushRetryMs) {
    s_sending.store(false, std::memory_order_release);
    return;
  }
  bool ok = sendToPhone(chr, s_scanJson);
  if (ok) {
    s_listPushed.store(true, std::memory_order_release);  // 仅成功才标记, 失败留待节流重试
    s_lastFailMs = 0;                                     // 成功即清失败计时, 允许后续新请求立即重发
  } else {
    s_lastFailMs = now;  // 记录失败时刻, 下次重试受节流约束
  }
  s_sending.store(false, std::memory_order_release);  // 释放发送权, 必在发送结束后
}

// ── 手机 ↔ 设备 蓝牙配对握手协议(参考 PhonePushActivity 的连网写法) ──────────────
// 完整交互(设备驱动扫描前置, 手机驱动后续握手):
//   0. 进入本页: 设备先起 Wi-Fi 扫描线程, 把周边 AP 列表缓存进 s_scanJson(此时 BT 尚未打开, 无需拆 BLE);
//      扫描完成(s_scanReady)后, 主循环 loop() 才拉起 BLE 广播。
//   1. 手机连接蓝牙并发送  {"cmd":"bt"}
//   2. 设备收到后回复      {"cmd":"bt","result":"ok"}
//   3. 手机显式发送 {"cmd":"wifi"} (无 info) 请求列表, 设备立即推送(无需重连):
//                          {"cmd":"wifi","result":[{"wifiname":"SSID","wifipassword":""}, ...]}
//      (设备不知道密码, wifipassword 留空; 列表已在进入本页时前置扫描好, 收到请求即推)
//      列表超长时由 sendToPhone 按 200 字节切片【顺序】下发(纯字节切片, 不带分片头);
//      手机端需在本轮 {"cmd":"wifi"} 请求内累积所有分片、拼接成完整 JSON 后再解析。
//   4. 手机选定网络下发    {"cmd":"wifi","info":{"wifiname":"SSID","wifipassword":"pwd"}}
//   5. 手机发送连接结果    {"cmd":"bt","result":"ok"}  (设备仅回 ack, 不重复扫描)
// 关键约束: 扫描已前置(进入即扫, 此时 BT 未起, 不争抢 SRAM, 故扫描不再拆 BLE);
//          连网(步骤4)仍要 esp_wifi_init, 与 BLE 争抢内部 SRAM, 故连网前必须 stopBluetoothFull() 拆 BLE,
//          否则 esp_wifi_init 返回 ESP_ERR_NO_MEM(0x101)。BLE 的重拉起统一放主循环 loop() 完成(不在 pthread 内 init)。

// 作用: 在报文里定位 key, 取其后 ':' 到 ',' / '}' / ']' 之间的片段作为值, 去首尾空白与引号。
//       用于兼容不严格引号的松散写法; 标准 JSON 优先交给 ArduinoJson。
// 【入参】s — 原始报文; key — 字段名(如 "wifiname")。
// 【返回值】std::string — 提取值(已去引号/空白); 找不到返回空串。
static std::string extractField(const std::string& s, const char* key) {
  const std::string needle(key);
  for (size_t pos = s.find(needle); pos != std::string::npos; pos = s.find(needle, pos + 1)) {
    // 仅当 key 前是分隔符({ , 空格 制表 [)才命中, 避免误匹配长单词中的前缀
    if (pos > 0 &&
        !(s[pos - 1] == '{' || s[pos - 1] == ',' || s[pos - 1] == ' ' || s[pos - 1] == '\t' || s[pos - 1] == '['))
      continue;
    size_t k = pos + needle.size();
    while (k < s.size() && (s[k] == ' ' || s[k] == '\t')) ++k;
    if (k >= s.size() || s[k] != ':') continue;
    k++;
    while (k < s.size() && (s[k] == ' ' || s[k] == '\t')) ++k;
    size_t end = k;
    while (end < s.size() && s[end] != ',' && s[end] != '}' && s[end] != ']') ++end;
    std::string val = s.substr(k, end - k);
    size_t a = 0, b = val.size();
    while (a < b && (val[a] == ' ' || val[a] == '\t' || val[a] == '"' || val[a] == '\'')) ++a;
    while (b > a && (val[b - 1] == ' ' || val[b - 1] == '\t' || val[b - 1] == '"' || val[b - 1] == '\'')) --b;
    return val.substr(a, b - a);
  }
  return "";
}

// 作用: 解析手机下发报文, 提取通用字段: cmd / 是否含 result 字段 / info.wifiname / info.wifipassword。
//       先走 ArduinoJson(标准 JSON); 解析失败回退 extractField 兼容松散写法。
//       hasResult 用于区分"初始握手 {cmd:bt}"(无 result, 需扫描) 与"手机回传的连接结果 {cmd:bt,result:ok}"(有 result,
//       仅 ack)。
// 【入参】data — 手机 WRITE 的原始字符串。
// 【出参】cmd — 命令字("bt"/"wifi"/...); hasResult — 报文是否含 "result" 字段;
//        ssid/password — wifi 指令的凭据(非 wifi 指令时为空)。
// 【返回值】bool — true=成功解析到非空 cmd。
static bool parsePhoneMessage(const std::string& data, std::string& cmd, bool& hasResult, std::string& ssid,
                              std::string& password) {
  cmd.clear();
  hasResult = false;
  ssid.clear();
  password.clear();
  JsonDocument doc;  // 作用: deserializeJson(doc, data) -> DeserializationError, 把 JSON 解析进 doc(空=成功)
  if (!deserializeJson(doc, data)) {
    const char* c = doc["cmd"] | "";
    cmd = c;
    // 作用: doc.containsKey("result") 判断顶层是否有 result 字段(true=手机回传的 ack/结果, false=初始握手)
    hasResult = doc.containsKey("result");
    JsonObject info = doc["info"];  // 作用: doc["info"] 取嵌套对象; 非对象时 info.isNull()==true
    if (info) {
      ssid = info["n"] | "";
      password = info["p"] | "";
    }
    return !cmd.empty();
  }
  // 松散写法回退(不严格引号)
  cmd = extractField(data, "cmd");
  ssid = extractField(data, "wifiname");
  password = extractField(data, "wifipassword");
  hasResult = (data.find("result") != std::string::npos);
  return !cmd.empty();
}

// 传给 Wi-Fi 连接 worker 的参数(堆分配, worker 内释放)
struct WifiConnectArg {
  std::string ssid;
  std::string password;
};

// 作用: 在 detached pthread 里阻塞连网(参考 PhonePushActivity::loadCloudListTrampoline 的连网段)。
//       HTTPS/TLS 与 WiFi 协议栈内部用 pthread-local-storage, 绝不可在 NimBLE 回调任务里直接 WiFi.begin/轮询,
//       故必须从 onWrite 回调里起 pthread worker。连网结束(成功/失败)后统一关射频, 与 PhonePush worker 同构。
// 【入参】arg — WifiConnectArg*(堆上), 函数取得后独占释放。
// 【返回值】nullptr。
// 前向声明: 见下方 stopBluetoothFull 定义(完整拆除 BLE 栈释放内存, 供连网前调用)
static void stopBluetoothFull();
// 前向声明: 见下方 startBleStack 定义(纯建栈逻辑, static 以便主循环在扫描后重新拉起 BLE)
static void startBleStack();

static void* wifiConnectWorker(void* arg) {
  std::unique_ptr<WifiConnectArg> a(reinterpret_cast<WifiConnectArg*>(arg));
  LOG_INF(TAG, "wifi connect: ssid=%s", a->ssid.c_str());
  // 【关键·必须先拆 BLE】BLE(NimBLE host + BT 控制器)仍驻留时会与 Wi-Fi 争抢内部 SRAM,
  // 导致 esp_wifi_init 返回 ESP_ERR_NO_MEM(0x101)——即本次连网报"内存不足"的根因。
  // 连网前先完整拆除 BLE 释放内存(见 stopBluetoothFull 注释), 否则下面 begin 会反复 NO_MEM。
  stopBluetoothFull();
  // 作用: connectSavedWifiBlocking(ssid, password, tag, timeoutMs) -> bool
  //       扫描确认 AP 在范围 → setAutoReconnect(false) → 非阻塞 begin → 阻塞轮询至 WL_CONNECTED 且拿到非0 IP 或 20s
  //       超时; 期间 delay(200)+yield()+resetTaskWatchdogIfSubscribed() 喂看门狗。凭据由调用方解析好传入, 不碰 SD/NVS。
  const bool ok = connectSavedWifiBlocking(a->ssid, a->password, TAG, 20000);
  const char* result = ok ? "ok" : "password fail";
  if (ok) {
    LOG_INF(TAG, "wifi connect OK, ip=%s", WiFi.localIP().toString().c_str());
    // [2026-11-17 修复 扫码配网覆盖旧网络] addCredential/recordConnectionSuccess 只操作内存里的
    //   credentials 向量、自身不 load(); 而 save() 是把整个向量覆盖式写回 NVS。扫码绑定入口
    //   若开机后没走过任何 load 路径(进过"已保存网络"/Wi-Fi 设置/自动重连等), 内存向量是空的,
    //   直接 addCredential 会把 NVS 里之前配过的所有网络覆盖成只有本次这一个。
    //   与 main.cpp:2951/4135 已修路径同构: 写盘前先 load() 把 NVS 现有网络读进内存, 再追加/更新。
    //   作用: WIFI_STORE.load() —— 持 storeMutex 从 NVS("crosspoint"/"wifi")读出现有凭据到内存单例;
    //         线程安全(与 addCredential/setLastConnectedSsid 的写 NVS 同锁、同在本 worker 调用)。
    WIFI_STORE.load();
    // 连网成功 → 把凭据写入 NVS(WIFI_STORE): 供后续断网自动重连 / 其他联网 Activity 复用。
    // addCredential/setLastConnectedSsid 内部均持 storeMutex(基类), 在 pthread worker 内调用对 Web
    // 任务/主任务并发安全。
    // 作用: addCredential(ssid,password) —— ssid 已存在则更新密码, 否则追加(满 8 条拒绝), 再 save() 落盘。
    if (!WIFI_STORE.addCredential(a->ssid, a->password)) {
      LOG_ERR(TAG, "save wifi credential failed (nvs)");
    }
    // 作用: setLastConnectedSsid(ssid) —— 把本次网络设为默认重连目标并 save() 落盘。
    WIFI_STORE.setLastConnectedSsid(a->ssid);
  } else {
    LOG_ERR(TAG, "wifi connect failed/timeout");
  }
  // 【结束时关闭 Wi-Fi】连网任务结束, 无论成败都关射频省电(与 PhonePushActivity worker 末尾 WiFi.mode(WIFI_OFF) 同构)。
  if (WiFi.getMode() != WIFI_OFF) WiFi.mode(WIFI_OFF);
  // 连网结果以串口日志为准(LOG_INF "wifi connect OK" / LOG_ERR "wifi connect failed/timeout")。
  // 注: 上面 stopBluetoothFull 已完整拆除 BLE(与手机断开), 此处不再重新拉起 BLE——
  // 重起 BLE 需从 worker(pthread)调成员 startBluetooth, 既越界(无 this)又有在 pthread 内 init NimBLE 的线程顾虑;
  // 设备会在用户"退出本页再进入"时由 onEnter 自动重新拉起 BLE。sendToPhone 因 BLE 已拆而安全空转(不会崩)。
  std::string resp = "{\"cmd\":\"wifi\",\"result\":\"";
  resp += result;
  resp += "\"}";
  sendToPhone(chr, resp);  // BLE 已拆 -> isInitialized()=false, sendToPhone 直接返回, 不会发送也不会崩
  // 连网结果写入配网对话框状态机: 主循环检测到 CFG_DONE 后重绘弹窗"Wi-Fi配置成功/失败"。
  s_cfgOk.store(ok, std::memory_order_release);
  s_cfgState.store(CFG_DONE, std::memory_order_release);
  s_wifiBusy = false;  // 释放并发锁, 允许下一次连网
  return nullptr;
}

// 作用: 起一个 detached pthread 跑 wifiConnectWorker, 不阻塞 NimBLE onWrite 回调任务。
static void startWifiConnectWorker(const std::string& ssid, const std::string& password) {
  if (s_wifiBusy.exchange(true)) {  // 已有连网在跑, 跳过本次, 避免两次 connectSavedWifiBlocking 互相踩
    LOG_DBG(TAG, "wifi connect already in progress, skip");
    return;
  }
  // 一旦手机选定网络发起连接, 列表即作废: 清掉 s_scanReady, 避免后续重连的 onSubscribe 再推送过期列表。
  s_scanReady.store(false, std::memory_order_release);
  s_listPushed.store(false, std::memory_order_release);
  s_pendingWifiReq.store(false, std::memory_order_release);
  s_scanJson.clear();
  auto* a = new WifiConnectArg{ssid, password};
  // 改[2026-08 TaskWorker]: 不再运行时 pthread_create(堆碎片会导致 rc=12), 改为提交到开机常驻的 TaskWorker 线程。
  //   wifiConnectWorker(void*) 本体不变, 仍负责 delete a; 队列满则退回原失败兜底(释放 a + 解 busy 锁)。
  if (!TaskWorker::instance().submit(std::bind(wifiConnectWorker, a))) {
    LOG_ERR(TAG, "wifi connect TaskWorker submit failed");
    s_wifiBusy = false;
    delete a;
  }
}

// 作用: 在 detached pthread 里扫描周边 Wi-Fi(参考 wifiConnectWorker 的 pthread 写法)。
//       【改: 扫描前置】本函数现由 onEnter 在 BT 未起时调用, 不争抢 SRAM, 故不再 stopBluetoothFull 拆 BLE;
//       扫完关射频, 结果缓存到 s_scanJson 并置 s_scanReady; BT 的拉起交给主循环 loop()(避免 pthread 内 init NimBLE)。
// 【入参】arg — 未用(传 nullptr)。
// 【返回值】nullptr。
static void* wifiScanWorker(void* arg) {
  (void)arg;
  if (s_scanBusy.exchange(true)) return nullptr;  // 已有扫描在跑, 直接退出, 避免两次 scanNetworks 互相踩
  // 【改: 扫描前置】本函数在进入本页时由 onEnter 调用, 此时 BT 尚未拉起, 不存在与 BLE 争抢内部 SRAM 的问题,
  //      故【不再 stopBluetoothFull 拆 BLE】(也避免把已连手机踢掉)。扫完关射频即可。
  LOG_INF(TAG, "wifi scan: start (pre-scan, BT not up yet)");
  if (WiFi.getMode() == WIFI_OFF) WiFi.mode(WIFI_STA);  // 拉起 STA 供扫描
  // 同步扫描(阻塞, 在 pthread 里不卡 NimBLE host 任务), 返回可见 AP 数量
  const int n = WiFi.scanNetworks(/*async=*/false, /*show_hidden=*/false);
  // 构建列表 JSON: {"cmd":"wifi","result":[{"wifiname":"SSID","wifipassword":""}, ...]}
  // 设备不知道密码, wifipassword 留空; 手机端据已知网络匹配或提示用户输入。
  JsonDocument out;
  out["cmd"] = "wifi";
  JsonArray arr = out.createNestedArray("result");
  std::string lastSsid;  // 去重(scanNetworks 可能返回同名多 AP)
  int apIdx = 0;         // 去重后的序号, 仅用于日志展示
  for (int i = 0; i < n; ++i) {
    String s = WiFi.SSID(i);
    if (s.isEmpty()) continue;
    if (s == lastSsid.c_str()) continue;  // 跳过同名的重复条目
    lastSsid = s.c_str();
    JsonObject o = arr.add<JsonObject>();
    o["wifi"] = s.c_str();
    // o["wifipassword"] = "";
    // LOG_INF(TAG, "wifi scan AP[%d]: %s", apIdx, s.c_str());  // 把每个扫描到的 Wi-Fi 名打到日志, 便于核对
    ++apIdx;
    if (arr.size() >= 30) break;  // 列表封顶, 防止 JSON 过大撑爆 NOTIFY MTU/堆
  }
  WiFi.scanDelete();                                    // 释放扫描结果占用的堆
  if (WiFi.getMode() != WIFI_OFF) WiFi.mode(WIFI_OFF);  // 扫完关射频省电
  std::string buf;
  serializeJson(out, buf);
  s_scanJson = buf;                                    // 先写 JSON
  s_scanReady.store(true, std::memory_order_release);  // 再置就绪(读者 acquire 可见整段 JSON)
  // LOG_INF(TAG, "wifi scan done: %d AP(s), list=%s", n, buf.c_str());
  s_scanBusy = false;
  return nullptr;
}

// 作用: 起一个 detached pthread 跑 wifiScanWorker, 不阻塞 NimBLE onWrite 回调任务。
static void startWifiScanWorker() {
  if (s_scanBusy.load()) {  // 已有扫描在跑, 跳过本次
    LOG_DBG(TAG, "wifi scan already in progress, skip");
    return;
  }
  // 改[2026-08 TaskWorker]: 同连网 worker, 提交到常驻线程; 队列满则解 scanBusy 锁兜底。
  if (!TaskWorker::instance().submit(std::bind(wifiScanWorker, nullptr))) {
    LOG_ERR(TAG, "wifi scan TaskWorker submit failed");
    s_scanBusy = false;
  }
}

// 命名子类：标准 C++，可读、可复用、好调试
class BookCharCallbacks : public NimBLECharacteristicCallbacks {
 public:
  // 作用: 手机订阅/取消订阅本特征的通知(CCCD)时由协议栈回调。
  //       记录 s_phoneSubscribed, 供 sendToPhone 判断是否真有手机在听(未订阅时 notify 无效)。
  void onSubscribe(NimBLECharacteristic* pCharacteristic, NimBLEConnInfo& connInfo, uint16_t subValue) override {
    s_phoneSubscribed = (subValue != 0);  // 0=取消订阅, 非0=已订阅(通知已开启)
    // 作用: 只要手机订阅过一次(subValue!=0), 即标记"曾建立连接", 供二维码页判断后续"蓝牙关闭/断开"提示是否该显示。
    if (subValue != 0) s_btEverConnected = true;
    LOG_DBG(TAG, "onSubscribe subValue=%u", subValue);
    // 注意: 订阅【不再】自动推送列表。列表只在手机显式发 {"cmd":"wifi"} 请求时才下发(见 onWrite)。
    // 手机退订时复位推送/待发标志, 允许它重订阅+重发请求后再次拿到列表(避免漏推)。
    if (!s_phoneSubscribed) {
      s_listPushed.store(false, std::memory_order_release);
      s_pendingWifiReq.store(false, std::memory_order_release);
    }
  }

  // 作用: 手机 WRITE 本特征时回调(NimBLE host 任务上下文)。
  //       在此只做"解析 + 起 worker", 绝不阻塞: 解析是纯字符串操作(廉价),
  //       真正的阻塞连网放到 detached pthread(connectSavedWifiBlocking 会 WiFi.begin + 轮询,
  //       若在回调任务里直接跑会卡死 BLE host 任务)。
  void onWrite(NimBLECharacteristic* pCharacteristic, NimBLEConnInfo& connInfo) override {
    // 取收到的数据：getValue<std::string>() 返回 std::string
    std::string data = pCharacteristic->getValue<std::string>();
    LOG_DBG(TAG, "onWrite data:%s", data.c_str());
    // 协议(见文件头注释):
    //   1. 手机发送 {"cmd":"bt"}                  -> 步骤2 回 ok(列表已前置扫描, 订阅/请求即推送)
    //   3. 手机发送 {"cmd":"wifi"}                -> 显式请求, 立即推送前置扫好的 Wi-Fi 列表
    //   4. 手机发送 {"cmd":"wifi","info":{...}}   -> 起 pthread worker 连网
    //   5. 手机发送 {"cmd":"bt","result":"ok"}    -> 连接结果 ack, 仅回 ok, 不重复扫描
    std::string cmd, ssid, password;
    bool hasResult = false;
    if (!parsePhoneMessage(data, cmd, hasResult, ssid, password)) {
      LOG_DBG(TAG, "onWrite: ignored (empty cmd)");
      return;
    }
    if (cmd == "vrfinish") {
      // 手机显式要求结束本配对页: 先回 ack(手机据此收尾), 再置标志交由主循环 loop() 调 finish()。
      //   不在本回调(NimBLE host 任务)里直接 finish(): 后者操作 activity 栈, 跨任务调用不安全。
      sendToPhone(pCharacteristic, "{\"cmd\":\"vrfinish\",\"result\":\"ok\"}");
      s_vrFinishRequested.store(true, std::memory_order_release);
      LOG_INF(TAG, "onWrite: recv vrfinish -> request finish");
      return;
    } else if (cmd == "bt") {
      // 步骤1/2: 立即回应 {"cmd":"bt","result":"ok"}。Wi-Fi 列表已在进入本页时前置扫描并缓存,
      //          手机订阅后由 onSubscribe / loop 兜底推送, 握手阶段【不再触发扫描】。
      sendToPhone(pCharacteristic, "{\"cmd\":\"bt\",\"result\":\"ok\"}");
      if (hasResult) {
        // 步骤5: 手机回传的连接结果 ack —— 仅记录, 不重复扫描。
        LOG_INF(TAG, "recv bt result ack from phone (connection done)");
      }
      // 注意: 不再在握手时 startWifiScanWorker(); 扫描已前置到 onEnter。
    } else if (cmd == "wifi") {
      if (!ssid.empty()) {
        // 步骤4: 手机选定网络并下发凭据 -> 进入配网对话框(CONNECTING), 起 pthread worker 连网。
        //       连网前 stopBluetoothFull 释放内存(见 startWifiConnectWorker 内部)。
        s_cfgSsid = ssid;  // 记录目标 SSID 供配网对话框显示(须先于 s_cfgState 写, 保证 render 读到)
        s_cfgPassword = password;  // [2026-10-09] 同时留存密码, 供失败后确认键"重试"复用
        s_cfgState.store(CFG_CONNECTING, std::memory_order_release);  // 弹窗切到"正在配置"
        startWifiConnectWorker(ssid, password);
      } else {
        // 步骤3: 手机显式发送 {"cmd":"wifi"} (无 info) = 请求 Wi-Fi 列表; 立即把已前置扫好的列表推过去。
        //       复位 s_listPushed 以便重复请求可重发; 置 s_pendingWifiReq 让 loop 在列表尚未扫好时兜底补发;
        //       清 s_lastFailMs 使本次新请求不受上轮节流限制, 立即重试。
        LOG_INF(TAG, "onWrite: recv wifi list request {\"cmd\":\"wifi\"}");
        s_listPushed.store(false, std::memory_order_release);
        s_lastFailMs = 0;  // 新请求: 解节流, 允许本次立即发送(即便上轮曾失败被节流)
        s_pendingWifiReq.store(true, std::memory_order_release);
        tryPushScanList();
      }
    } else {
      LOG_DBG(TAG, "onWrite: unknown cmd=%s", cmd.c_str());
    }
  }

  void onRead(NimBLECharacteristic* pCharacteristic, NimBLEConnInfo& connInfo) override {
    // 可选：手机 READ 时回当前值
  }
};

// 【作用】每帧检查输入, 满足任一退出条件就离开本页。本页是纯展示页, 没有可选中的元素, 所以不处理方向键。
// 【入参】无(输入统一从基类的 mappedInput 成员读取)。
// 【返回值】无。真正的"退出"由 finish() 内部的 activityManager.popActivity() 完成。
void VRCodeActivity ::loop() {
  // [e39p1 低内存救急 2026-09-08] VR UI 活跃期间持续回收差分基准帧 _prevFb(52KB), 给 BLE 建栈 /
  //   esp_wifi_init 腾连续 DRAM, 缓解 BLE_INIT: Malloc failed(见用户日志 327298 startBleStack → 330318 失败)。
  //   机制(参考 CloudBookDownloadActivity): 首帧渲染完成(+ kReleasePrevFbDelayMs 延时)后释放; 之后若渲染把
  //   _prevFb 经 ensurePrevFrameBuffer 重建回来(prevFbReallocated_), 重置释放计时, 待下一帧渲染完成后再释放,
  //   形成 ping-pong, 尽量让 _prevFb 在内存压力窗口(建栈/连网)保持释放态。onExit 统一 ensurePrevFrameBuffer + forceSoftClearNext 恢复(白刷全清, 2026-10-26 对齐 PhonePush)。
  if (prevFbRelMs_ != 0 && (millis() - prevFbRelMs_) > kReleasePrevFbDelayMs) {
    if (!prevFbReleased_) {
      const int heapBefore = ESP.getFreeHeap();
      const size_t largestBefore = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
      display.releasePrevFrameBuffer();   // 释放 ~52KB 连续 DRAM
      prevFbReleased_ = true;
      LOG_INF(TAG, "released _prevFb (VR UI): free %d -> %d, largest %u -> %u bytes",
              heapBefore, ESP.getFreeHeap(), (unsigned)largestBefore,
              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    } else if (prevFbReallocated_) {
      const int heapBefore = ESP.getFreeHeap();
      const size_t largestBefore = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
      display.releasePrevFrameBuffer();   // 渲染重建后再次释放
      prevFbReallocated_ = false;
      LOG_INF(TAG, "re-released _prevFb (reallocated): free %d -> %d, largest %u -> %u bytes",
              heapBefore, ESP.getFreeHeap(), (unsigned)largestBefore,
              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
  }
  // 检测渲染把 _prevFb 重建回来(基准帧被重新分配): 置位 prevFbReallocated_ 并重置释放计时, 下一窗口再释放。
  if (prevFbReleased_ && !prevFbReallocated_ && display.getPrevFrameBuffer() != nullptr) {
    prevFbReallocated_ = true;
    prevFbRelMs_ = millis();   // 重新计时, 待本次渲染完成 + 延时后再释放
    LOG_DBG(TAG, "_prevFb reallocated by render, re-arm release timer");
  }
  // [2026-10-20 不闪优化] 首帧画完后释放 _prevFb 并起 Wi-Fi 扫描(对应 onEnter 的 deferPostFirstRender_):
  //   让首帧用保留的 _prevFb 走差分(不黑闪), 同时释放仍排在 esp_wifi_init(~15ms 后于起扫)之前, 不回归 NO_MEM。仅执行一次。
  if (deferPostFirstRender_ && everRendered_) {
    deferPostFirstRender_ = false;
    if (!prevFbReleased_) {
      const size_t largestBefore = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
      display.releasePrevFrameBuffer();  // 释放 ~52KB 连续 DRAM(幂等: _prevFb 为 null 时直接返回)
      prevFbReleased_ = true;
      LOG_INF(TAG, "released _prevFb after first render (deferred): largest %u -> %u bytes",
              (unsigned)largestBefore, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
    prevFbRelMs_ = millis();   // ping-pong 计时起点(已释放, 后续窗口维持释放态)
    startWifiScanWorker();      // 现在起扫: esp_wifi_init 跑在释放之后, 拿到 52KB 连续块
    // [2026-11-09 黑基准差分·对齐电脑传输] 首帧差分上屏后才开黑基(与 CrossPointWebServerActivity
    //   同款时机): 若在 onEnter 就开, 建立帧(0x10 写黑 + GC 强驱)会打断本页 2026-10-20
    //   "首帧用保留 _prevFb 差分进场不黑闪"的优化。此后本页推屏走 LUT_DU_BLACKBASE 差分
    //   (~410ms): QR 码黑模块由 BB 组 14 帧黑驱拉实(浅字修复); 蓝牙状态/配网弹窗切换不再
    //   "GC 黑闪"(本页 _prevFb 常释放态, 旧路径每次 displayBuffer 都降级成整屏 GC 黑闪)。
    //   黑基分支不使用 _prevFb → displayBuffer 不再 ensure 基准帧, 上方 ping-pong 释放窗口
    //   自然保持释放态, BLE 建栈/Wi-Fi 时序不受影响。建立帧: 面板已有同画面时走静默建立
    //   (零闪), 内容变化时走一次 GC; 空闲断屏/异常 RST 由 main.cpp 门控 + FreeInkDisplay
    //   _panelResetPending 安全网全局兜底(与电脑传输完全一致)。扫码绑定与扫码重新配网
    //   两个入口同进本页, 一处接线两入口同时生效。
    display.setBlackBaseMode(true);
  }
  // 配网对话框状态变化 -> 触发一次重绘(CONNECTING/DONE 弹窗需要刷新屏幕, 且只在切换时画一次)。
  static int s_lastDrawnState = CFG_IDLE;
  const int cfgState = s_cfgState.load(std::memory_order_acquire);
  if (cfgState != s_lastDrawnState) {
    s_lastDrawnState = cfgState;
    requestUpdate();
  }
  // 连接状态变化也要触发重绘: 手机订阅/退订(s_phoneSubscribed)或 BLE 初始化状态(NimBLEDevice::isInitialized)
  // 改变时, 二维码页需实时在"二维码"与"蓝牙已关闭"提示之间切换。两个静态量记录上一帧状态, 变化即重绘。
  static bool s_lastSub = s_phoneSubscribed;
  static bool s_lastInit = NimBLEDevice::isInitialized();
  const bool subNow = s_phoneSubscribed;
  const bool initNow = NimBLEDevice::isInitialized();
  // [2026-10-20 不闪优化] btInactive = s_btEverConnected && (!isInitialized || !subscribed): 仅当本页曾与手机建立连接时,
  //   订阅/初始化变化才会把 QR 页切到"蓝牙已关闭"提示; 进场初期 BLE 起栈导致 isInitialized 由 false->true 时
  //   s_btEverConnected 仍为 false, QR 页内容恒定, 该变化纯属噪声。先无条件同步上帧记录, 再仅当"曾连接"时
  //   才 requestUpdate(), 跳过进场噪声重绘(本页 _prevFb 常释放态, 每次 displayBuffer 都降级成 GC 黑闪)。
  //   渲染侧内容签名仍是双保险: 即便漏过此处, 内容未变也会在 render() 内整帧跳过。
  if (subNow != s_lastSub || initNow != s_lastInit) {
    s_lastSub = subNow;
    s_lastInit = initNow;
    if (s_btEverConnected) requestUpdate();
  }
  // 手机显式下发 {"cmd":"vrfinish"} -> 结束本页。finish() 弹栈回首页并触发 onExit 关蓝牙 + Wi-Fi。
  //   此处是主循环(主任务上下文), 与 loop() 里既有 finish() 调用同构, 跨任务安全; onWrite 里只置标志不调 finish()。
  //   放在连接状态判断之前, 保证即便处于 CFG_CONNECTING 也能被显式结束(不受"配网中忽略返回键"的限制)。
  if (s_vrFinishRequested.load(std::memory_order_acquire)) {
    s_vrFinishRequested.store(false, std::memory_order_release);  // 先清标志, 防止 finish 后本帧残留再次触发
    finish();
    return;
  }
#ifdef DTESTMODE
  // 【DTESTMODE 自动连网】进入本页满 5s 且尚未触发过(且当前没有配网流程在跑)时,
  // 直接用编译期注入的 WifiName/WifiPassword 走与手机下发凭据完全相同的连网流程:
  //   1) 状态机切 CFG_CONNECTING -> loop 上方的状态变化检测触发重绘, 弹"Configuring Wi-Fi..."对话框;
  //   2) startWifiConnectWorker 提交 TaskWorker(s_wifiBusy 防并发, 与手机路径共用同一把锁);
  //   3) worker 内 stopBluetoothFull 拆 BLE -> connectSavedWifiBlocking 阻塞连网 -> CFG_DONE 显示结果弹窗。
  // 守卫: cfgState==CFG_IDLE 才触发(手机在 5s 内已发起配网则不抢跑); WifiName 为空串则跳过(参数未注入)。
  if (!s_dtestTriggered.load(std::memory_order_acquire) && s_cfgState.load(std::memory_order_acquire) == CFG_IDLE &&
      (millis() - s_dtestEnterMs) >= kDTestAutoConnectMs) {
    s_dtestTriggered.store(true, std::memory_order_release);  // 先置位, 保证整个生命周期只触发一次
    if (WifiName[0] == '\0') {
      LOG_ERR(TAG, "DTESTMODE: WifiName empty, skip auto connect");
    } else {
      LOG_INF(TAG, "DTESTMODE: %lums elapsed, auto connect to ssid=%s", kDTestAutoConnectMs, WifiName);
      s_cfgSsid = WifiName;  // DTESTMODE: 记录注入 SSID 供对话框显示(先于 s_cfgState 写, 保证 render 读到)
      s_cfgPassword = WifiPassword;  // [2026-10-09] DTESTMODE 同理留存密码供重试
      s_cfgState.store(CFG_CONNECTING, std::memory_order_release);  // 弹窗切到"正在配置"(与手机下发凭据同路径)
      startWifiConnectWorker(WifiName, WifiPassword);
    }
  }
#endif
  // 【改: 扫描前置】进入本页时 onEnter 已先起 Wi-Fi 扫描; 此处(主任务上下文, 安全)在扫描完成(s_scanReady)
  // 且 BLE 尚未初始化时拉起 BLE 广播, 等手机连接取列表。不能在 pthread 里直接 NimBLEDevice::init(线程顾虑),
  // 故放回主循环完成重广播。扫完即开 BT, 全程不拆 BLE, 手机无需重连。
  if (s_scanReady.load(std::memory_order_acquire) && !NimBLEDevice::isInitialized()) {
    startBluetooth();  // 内部调 startBleStack: 重建 server/service/chr + 重启广播
  }
  // 仅在手机已显式请求({"cmd":"wifi"})后才兜底推送: 若请求时列表尚未扫好, 这里每帧检测,
  // 待列表就绪即补发一次(由 s_listPushed 防重发); 发成功后清掉待发标志, 停止轮询。
  // 注意: 订阅(onSubscribe)不再自动推送, 列表只因手机请求而发。
  if (s_pendingWifiReq.load(std::memory_order_acquire)) {
    tryPushScanList();
    if (s_listPushed.load(std::memory_order_acquire)) {
      s_pendingWifiReq.store(false, std::memory_order_release);  // 已发出, 清除待发
    }
  }
  int x = 0;
  int y = 0;
  // ── 返回按键: 配网对话框三态处理 ──
  //   DONE:    结果弹窗下, 确认/返回/点击 -> 返回主界面(finish -> onExit 关闭蓝牙 + Wi-Fi)。
  //   IDLE:    等待手机操作阶段, 保留原"任意键返回"行为(与改造前一致)。
  //   CONNECTING: 正在配网, 忽略返回键, 避免误触打断连网(android 侧 worker 仍在跑)。
  if (cfgState != CFG_CONNECTING) {
    // 作用: wasReleased(Button) 判断该键在本帧是否发生了"抬起"边沿(用抬起而非按下, 避免与上一页的按键连击串页);
    //       wasScreenTapped(x, y) 判断本帧是否有单击, 命中时把触点坐标写回 x / y(此处不关心落点, 全屏可点)。
    // 三个条件取或: 物理返回键、确认键、屏幕任意位置单击, 都算"返回主界面"。
    // 【防误退·2026-09-04】进入本页后 kEntryGuardMs 窗口内, 屏蔽 Back/Confirm 抬起沿触发的退出:
    //   进入 VR 用的 Confirm/Back 抬起沿(上一页以 wasReleased(Confirm) 导航进本页)与"返回"判定是同一事件,
    //   若释放沿滞后 1~2 帧发生(手指稍停留/长按进页后松手), 会被本页首帧/次帧读到 -> 一进即退。
    //   窗口仅 400ms(人类主动按返回的反应远慢于此), 不影响后续正常退出。本改动不触碰蓝牙/Wi-Fi 任何逻辑。
    const bool inEntryGuard = (millis() - s_enterMs) < kEntryGuardMs;
    if (inEntryGuard) return;  // 防误退窗口内不响应退出/重试

    // [2026-10-09] 配网失败态(DONE 且未成功): 确认键改作"重试" —— 用本轮手机下发的同一组凭据
    //   (s_cfgSsid + s_cfgPassword) 重新发起一次连接, 状态机切回 CONNECTING, 弹窗重绘为"正在配置"。
    //   背景: connectSavedWifiBlocking 已改为"不自动重试、单轮等 30s、失败即返回 false",
    //   故此处给一个手动重试入口, 避免失败后只能退出重进并重新扫码。
    //   注意: 首次连网时 wifiConnectWorker 已 stopBluetoothFull() 拆掉 BLE, 重试无需也不依赖 BLE,
    //   结果只在设备弹窗呈现(与首次一致); s_wifiBusy 防并发重复提交。
    const bool cfgFailed = (cfgState == CFG_DONE && !s_cfgOk.load(std::memory_order_acquire));
    if (cfgFailed && mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      if (!s_cfgSsid.empty()) {
        LOG_INF(TAG, "retry Wi-Fi config: ssid=%s", s_cfgSsid.c_str());
        s_cfgOk.store(false, std::memory_order_release);
        s_cfgState.store(CFG_CONNECTING, std::memory_order_release);  // 弹窗切回"正在配置"
        startWifiConnectWorker(s_cfgSsid, s_cfgPassword);              // 内部 s_wifiBusy 防并发
      } else {
        LOG_ERR(TAG, "retry Wi-Fi config: no ssid stored, skip");
      }
      return;
    }
    // 其余(成功态 / IDLE): Back 与 Confirm 都返回主界面(维持原语义)
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      finish();
    }
  }
}

static void startBleStack() {
  // 作用: 拉起 BLE GATT server(peripheral 角色), 广播配对服务, 让手机 App 扫码后连接并推送书籍。
  //       退出路径说明: onExit 现已改调 stopBluetoothFull()(见其注释), 会完整 deinit(true) 并把
  //       srv/svc/chr/cb 全部置空, 因此"退出 VR 页 → 再进入"是【从零重建】而非复用。下面的两个守卫正好
  //       覆盖这两种历史形态:
  //         - srv==nullptr(已被 stopBluetoothFull 置空 / 首次进入): 重建 server/service/chr + svc->start(),
  //           避免重复注册进 GATT 数据库(重复 start 会注册两份同名服务)。
  //         - srv!=nullptr(理论上的复用分支, 当前 onExit 不走): 直接复用已有对象, 只重建 cb + 重启广播。
  //       init 幂等(NimBLEDevice.cpp:895 用 if(!m_initialized) 包裹, 已初始化直接返回);
  //       createServer 在 m_pServer!=nullptr 时直接返回已有对象(NimBLEDevice.cpp:createServer);
  //       配合 srv==nullptr 守卫, 本函数可重入, 不会出现双初始化/双服务。
  const std::string& btName = DeviceUtils::getSerialNumber();
  LOG_DBG(TAG, "startBleStack btName:%s", btName.c_str());
  if (!NimBLEDevice::isInitialized()) {
    if (!NimBLEDevice::init(btName.c_str())) {
      // [2026-09-14] NimBLE 建栈失败(BT 控制器需 ~45KB 连续内部 RAM, 堆碎片/不足时分配不到)。
      //   按用户要求: 出现该错误不再每 11ms 无退避重试刷屏, 而是直接静默重启整理堆 ——
      //   重启前把 type=2 写入 NVS(NvsStore reopnT=2), 重启后 setup() 路由块读到 type=2 直接
      //   重进本页(软重启后堆干净, 建栈大概率成功), 不回主页让用户再手点一遍。
      //   防循环: main.cpp 路由块带 VR_BLE_RESTART_MAX 预算(连续重启超 3 次退回主页), 且本页
      //   建栈成功时会调 vrcodeBleRestartBudgetReset() 清零计数, 预算只对"连续失败"生效。
      LOG_ERR(TAG, "NimBLE init failed -> silent restart (type=2, will re-enter VRCode)");
      NvsStore::instance().setReopenFile(2, "");  // path 留空: 本记录只需 type, 路由块不读 path
      // [2026-10-20] 软重启前弹"正在跳转"toast: 明示"正在切换", 避免用户以为设备死机。
      //   GUI.drawPopup 内部已 displayBuffer() 推屏; delay 等 e-ink BUSY 完成再重启, 保证 toast 真实上屏。
      GUI.drawPopup(renderer, tr(STR_JUMPING));
      delay(1200);  // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏可见
      silentRestart();                            // 置 RTC 标志(target=home) + ESP.restart(), 不返回
      return;
    }
    // 建栈成功: 堆状态健康, 清零"VR BLE 失败重启"预算计数(只统计连续失败, 成功即复位)。
    vrcodeBleRestartBudgetReset();
  }
  // 仅首次创建 server / service / characteristic; 之后复用, 避免重复建服务导致 GATT 数据库里出现重复服务。
  if (srv == nullptr) {
    srv = NimBLEDevice::createServer();
    svc = srv->createService(SERVICE_UUID);
    chr = svc->createCharacteristic(CHARACTERISTIC_UUID,
                                    NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::NOTIFY);
    svc->start();  // svc->start() 仅在服务建好后调用一次; 重复调用会把服务重复注册进 GATT 数据库, 故置于 srv==nullptr
                   // 分支内
  }
  // 每次进入新建一个回调对象(退出时已 delete), 并挂到特征上。
  cb = new BookCharCallbacks();
  chr->setCallbacks(cb);
  // 作用: 配置广播包(关键坑: BLE 广播包上限 31 字节, BLE_HCI_MAX_ADV_DATA_LEN=31)。
  //       若把 128 位 UUID(18B)+名字"AI-Reader"(11B)+flag(3B)=32B 全塞进广播包, 名字会被容量守卫静默丢弃,
  //       手机按名字过滤会扫不到。故 UUID 留广播包(flag+UUID=21B<31B), 名字改走 scan response。
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->addServiceUUID(SERVICE_UUID);  // 128 位 UUID 进广播包, 供 App 按 FE10 过滤
  adv->enableScanResponse(true);      // 开启 scan response, 名字走响应包而非广播包, 避免超限被丢弃
  adv->setName(btName.c_str());       // "AI-Reader" 进 scan response(11B), 手机主动扫描后可见
  // 作用: 启动可发现广播。返回值: true=ble_gap_adv_start 成功, false=失败(未同步/数据非法/控制器错)。
  //       必须检查返回值: 否则即便失败也照打 "bt startAdvertising", 会误判已广播。
  bool advOk = NimBLEDevice::startAdvertising();
  LOG_INF(TAG, "bt startAdvertising -> %s", advOk ? "OK" : "FAILED");
}

void VRCodeActivity::startBluetooth() {
  // 作用: 进入本页时的 BLE 拉起入口(成员函数)。实际建栈逻辑在 startBleStack()(static, 主循环扫描后亦可复用)。
  startBleStack();
}

// 作用: 完整拆除 BLE 栈(含 BT 控制器), 释放其占用的内部 SRAM, 供后续 esp_wifi_init 腾出足够连续内存。
//       必须在"调 WiFi.begin / WiFi.mode(WIFI_STA) 之前"调用, 否则 BLE 与 Wi-Fi 争抢内部 SRAM →
//       esp_wifi_init 返回 ESP_ERR_NO_MEM(0x101), 即本页连网报"内存不足"的根因。
//       安全顺序(2026-11-17 修订): 先停广播 → 断开所有已连手机并【同步等待连接清零】
//       → deinit(true) 带成功确认+重试(至多 3 次) → 释放控制器内存; 若直接 deinit(true) 而手机仍连着,
//       会在删除内部 client 的 ~NimBLEClient::deleteServices() 时踩到不一致状态 → InstrFetchProhibited
//       (这正是旧 onExit 直接调 deinit(true) 崩溃的根因, 见 stopBluetooth 注释);
//       且不等连接清零就 deinit 会让 ble_hs_stop rc=2 失败、BT 射频不释放 → WiFi 被共存挤失败(见第 2 步注释)。
// 【返回值】无。执行后 srv/svc/chr/cb 全部置空, NimBLE 不再初始化。
static void stopBluetoothFull() {
  if (!NimBLEDevice::isInitialized()) {
    srv = nullptr;
    svc = nullptr;
    chr = nullptr;  // 已释放, 仅把静态指针归零避免悬空引用
    cb = nullptr;
    return;
  }
  NimBLEDevice::stopAdvertising();
  // 断开所有已连手机: 避免 deinit(true) 清理阶段删除仍活跃 client 时崩溃(InstrFetchProhibited)。
  if (srv) {
    const std::vector<uint16_t> peers = srv->getPeerDevices();
    if (!peers.empty()) {
      // [2026-11-17 WiFi 失败修复] 第 1 步: 对每个活动连接发起终止。
      // 作用: srv->disconnect(connHandle, reason=BLE_ERR_REM_USER_CONN_TERM(0x13)) -> bool,
      //       内部即 ble_gap_conn_terminate —— 【异步】发起, 立即返回, 连接并未消失。
      for (uint16_t h : peers) {
        const bool termOk = srv->disconnect(h);
        LOG_INF(TAG, "[BLE-STOP] terminate conn=%u -> %s", h, termOk ? "OK" : "FAIL");
      }
      // [2026-11-17 WiFi 失败修复] 第 2 步: 【同步等待】连接真正清零再 deinit(核心修复)。
      // 作用: ble_gap_conn_active() -> int, host 层当前活动连接数; 终止完成后(收到 HCI
      //       disconnect complete 事件, 触发 onDisconnect 回调)才归零。轮询至 0, 上限 2s。
      //   为什么必须等: 旧实现 disconnect 后立刻 deinit(true) → nimble_port_stop → ble_hs_stop
      //   撞上"仍在终止中"的连接 → "failed to terminate connection; rc=2" → host/控制器未拆
      //   → BT 射频仍占共存窗口 → WiFi 关联/4-way 握手报文被挤丢 → 连接失败
      //   (wififail.log 实证: reason=4 ASSOC_EXPIRE / reason=15 4WAY_HS_TIMEOUT / 30s 纯超时,
      //    且每次失败前 1ms 都有 ble_hs_stop rc=2; 无 BT 会话同 AP 全部秒连成功)。
      int waited = 0;
      while (ble_gap_conn_active() > 0 && waited < 2000) {
        delay(20);  // 作用: vTaskDelay 让出 CPU(本函数跑在 wifiConnectWorker pthread 里, 可安全 delay)
        waited += 20;
      }
      LOG_INF(TAG, "[BLE-STOP] conn drained: waited=%dms active=%d", waited, ble_gap_conn_active());
    }
  }
  // [2026-11-17 WiFi 失败修复] 第 3 步: deinit 带【成功确认 + 重试】。
  // 作用: NimBLEDevice::deinit(clearAll) -> bool(本版本签名 NimBLEDevice.h:129),
  //       true = nimble_port_stop 成功且 host+BT 控制器已拆; false = ble_hs_stop 失败、栈还活着。
  //   至多重试 3 次: 等待窗口内偶发未清零的连接收尾后, 第二次 deinit 即可成功。
  //   注意: clearAll=true 即使 stop 失败也会删除 server 对象( NimBLEDevice.cpp:1054 的
  //   clearAll 块不看 rc), 故重试用的 deinit(true) 不会二次踩已删对象(m_pServer 已被置空)。
  bool bleDown = false;
  for (int attempt = 1; attempt <= 3 && !bleDown; ++attempt) {
    bleDown = NimBLEDevice::deinit(true);
    if (!bleDown) {
      LOG_ERR(TAG, "[BLE-STOP] deinit attempt %d/3 incomplete (host still up), retrying", attempt);
      delay(100);  // 给 BLE host 任务时间处理剩余终止事件
    }
  }
  if (bleDown) {
    LOG_INF(TAG, "[BLE-STOP] nimble host+controller fully down");
  } else {
    // 三次都没停干净: 射频仍被 BLE 占用, 后续 WiFi.begin 大概率被共存挤失败 —— 留痕追责。
    LOG_ERR(TAG, "[BLE-STOP] NimBLE host STILL UP after 3 deinit attempts (WiFi may fail)");
  }
  // [优化 2026-09-22] deinit(true) 只 disable+deinit 控制器, 但【不释放】 BT 控制器预留的 ~64KB DRAM
  //   (nimble_port_deinit 只调 esp_bt_controller_disable/deinit, 不调 esp_bt_mem_release)。这 64KB 不回堆
  //   → onExit 里 ensurePrevFrameBuffer() 要的 52KB 连续块永远凑不出 → 只能走 silentRestart 软重启整理堆,
  //   导致"从 VRCode 返回设置"慢 ~1.6s。故 deinit 成功后显式 esp_bt_mem_release(ESP_BT_MODE_BLE) 把控制器
  //   内存还回 DRAM 堆, 使 _prevFb 能就地分配 → onExit 不再触发静默重启, 直接差分刷新返回(约快 40%)。
  //   再次进入 VRCode 时 NimBLEDevice::init() → esp_bt_controller_init() 会重新预留该内存, 无副作用。
  //   [2026-11-17] 仅在 host 确认已拆(!isInitialized)时才释放, 与上面的重试语义一致。
  if (!NimBLEDevice::isInitialized()) {
    esp_bt_mem_release(ESP_BT_MODE_BLE);  // 回收 BT 控制器 ~64KB DRAM, 供 _prevFb(52KB) 就地分配
  }
  // deinit 之后 srv/svc/chr 指向的对象已被释放, 必须置空; 下次 startBluetooth 会重建。
  srv = nullptr;
  svc = nullptr;
  chr = nullptr;
  delete cb;  // cb 是本项目 new 的, NimBLE 不负责释放, 必须手动删; delete nullptr 安全。
  cb = nullptr;
}

bool VRCodeActivity::teardownBleForWifi() {
  // 外部统一入口(语义见头文件注释)。只在本页确实持有活跃 server 时才真正拆栈 —— 这样可避免
  // "本页先 deinit, 而栈实际由 SdFileBleActivity 持有且仍有手机连着"时, ~NimBLEClient 删除活跃
  // client 触发 InstrFetchProhibited(stopBluetoothFull 注释里记录的崩溃)。
  if (srv == nullptr) {
    // 本页未持有 server: 只归零自身句柄(可能是上次异常留下的非空值), 绝不碰栈。
    srv = nullptr;
    svc = nullptr;
    chr = nullptr;
    delete cb;  // delete nullptr 安全
    cb = nullptr;
    return false;
  }
  LOG_INF(TAG, "[MEM] free heap before BLE teardown: %d bytes", ESP.getFreeHeap());
  stopBluetoothFull();  // 内部按安全顺序: 停广播 -> 断所有 peer -> deinit(true) -> 句柄归零
  LOG_INF(TAG, "[MEM] free heap after BLE teardown: %d bytes", ESP.getFreeHeap());
  return true;
}

void VRCodeActivity::stopBluetooth() {
  // 作用: 离开配对页时停止 BLE 广播并释放本项目 new 的回调对象 cb; 但【不再调用 NimBLEDevice::deinit(true)】。
  // 原因: 旧实现 onExit 调 deinit(true) 会先 nimble_port_stop() 停下 BLE host 任务, 再在清理阶段删除内部 client
  //       → ~NimBLEClient → deleteServices(); 拆栈竞争下 client 的 m_svcVec 处于不一致状态, 进 delete it 时
  //       虚表/堆已被踩 → PC=0 取指违例(崩溃 InstrFetchProhibited @ PC=0x00000000, 仅在退出 VR 页触发)。
  //       改为仅停广播 + 断开特征对 cb 的引用 + 释放 cb, 保留 NimBLE 栈与 server/service 存活,
  //       下次进入由 startBluetooth 复用(srv/svc/chr 保持非 null), 既消除崩溃又避免重复建服务。
  // 注: characteristic 析构不负责 delete 回调(NimBLECharacteristic.cpp:~NimBLECharacteristic 只删描述符),
  //       cb 须手动释放; 释放前先 setCallbacks(nullptr) 把特征内部 m_pCallbacks 指回默认回调,
  //       断开对即将释放对象的引用, 防止拆栈/后续回调落到已释放内存(use-after-free)。
  if (!NimBLEDevice::isInitialized()) return;
  NimBLEDevice::stopAdvertising();
  if (chr && cb) {
    chr->setCallbacks(nullptr);  // 断开特征对 cb 的引用, 避免 cb 释放后被回调到(UAF)
  }
  delete cb;  // cb 是本项目 new 的回调对象, NimBLE 不负责释放, 必须手动 delete(delete nullptr 安全)
  cb = nullptr;
  // 不调用 NimBLEDevice::deinit(true): 保留栈与 server/service/characteristic, srv/svc/chr 保持非 null 供复用。
}

// 作用: 构建本页二维码载荷 = 设备序列号 + 区域后缀(":0"/":1") + 机型号后缀(":m3"/":m4")。
//       配对协议本身不改(手机扫码后走原 BLE 配对流程), 仅在二维码文本内容上追加区域 + 机型号标识,
//       供手机 App 据此区分"国内/国外"版本逻辑(如服务器域名、功能开关)与"设备屏幕尺寸"(3.98"/4.2")。
// 【入参】serial — 设备序列号(来自 DeviceUtils::getSerialNumber(), 具 static storage 期引用, 传入安全)。
// 【返回值】std::string — 拼接后的二维码载荷: 区域由编译期宏 REGION_CN 决定(国外 ":0" / 国内 ":1");
//       机型号由编译期宏 FREEINK_DEVICE_E39P1_42 决定: 4.2" 板型(e39p1_42 / e39p1_42_cn)追加 ":m4",
//       其余 3.98" 板型(e39p1 / e39p1_cn 等)追加 ":m3"。两者均为最后一个参数段, 例如
//       e39p1_42_cn => "<serial>:1:m4"、e39p1 => "<serial>:0:m3"。
//       两宏均在 platformio.ini 注入(见 [env:e39p1_cn] 的 -DREGION_CN=1、[env:e39p1_42] 的
//       -DFREEINK_DEVICE_E39P1_42=1), 改 env 即切换, 无需改运行时代码。
// [2026-10-31] appendWifiReset: 为 true 时在载荷末尾追加 ":wifiReset" 段(在区域 + 机型号之后, 作为最后一个参数段),
//   手机 App 据此后缀识别"需重置网络后重配"; 默认 false 保持原行为(CMD:VR / 路由恢复等不加后缀)。
//   其它后缀(区域 / 机型号)拼接逻辑完全不变。
static std::string buildQrPayload(const std::string& serial, bool appendWifiReset) {
  // 区域后缀: 国内 ":1" / 国外(默认) ":0"
#ifdef REGION_CN
  std::string payload = serial + ":1";  // 国内
#else
  std::string payload = serial + ":0";  // 国外(默认)
#endif
  // 机型号后缀: 4.2" 板型(e39p1_42 / e39p1_42_cn)= ":m4", 其余 3.98" 板型= ":m3"。
  //   拼在区域后缀之后, 为二维码载荷最后一个参数段; 手机 App 据屏幕尺寸下发对应版式。
  //   ⚠️ 必须用【值判断 #if】而非【存在判断 #ifdef】: BoardConfig.h 会把未命令行定义的
  //      FREEINK_DEVICE_* 宏统一 #define 成 0(见 BoardConfig.h:62-64), 故 e39p1 / e39p1_cn 下该宏
  //      "存在但值为 0", #ifdef 会误判为真 → 永远走 ":m4"; 只有 #if 值判断(0=false / 1=true)才正确。
#if FREEINK_DEVICE_E39P1_42
  payload += ":m4";
#else
  payload += ":m3";
#endif
  // [2026-11-02 修正] 末尾追加 ":wifiReset": 作为二维码载荷最后一个参数段(在区域 / 机型号之后)。
  //   仅"扫码重新配网"(ScanQrReconfig)入口置 true; 普通"扫码绑定设备"(ScanQr / CMD:VR / 路由恢复)保持 false, 载荷与原版逐字节一致。
  if (appendWifiReset) payload += ":wifiReset";
  return payload;
}

// 【入参】RenderLock&& —— 渲染任务持有的互斥锁, 这里只做生命周期占位, 不取名(全程持有到函数返回)。
// 【返回值】无。末尾必须调 displayBuffer(), 否则只改了内存缓冲, 墨水屏不会刷新。
void VRCodeActivity ::render(RenderLock&&) {
  const int cfgState = s_cfgState.load(std::memory_order_acquire);

  // [2026-10-20 不闪优化] 先把"本帧会画到屏上的全部动态内容"算成一个签名, 仅当签名相对上帧变化时才真正绘制 + 推屏。
  //   目的: 消除"界面内容没变却反复 displayBuffer"造成的重复 GC 黑闪。本页 _prevFb 常处释放态(进场即释放 + loop
  //   ping-pong 持续释放), 每次 displayBuffer 都因 _prevFb 不可用而降级成 baseless FULL refresh(GC 黑闪), 故内容
  //   不变时绝对不能再去刷屏。签名的构成必须与下方实际绘制严格对应:
  //     · CFG_IDLE(QR 页): 内容只由 btInactive 决定(蓝牙曾连接后又失活才改画"蓝牙已关闭"提示, 否则画二维码);
  //       qrPayload 由出厂序列号恒定推导, 用其本身即可代表"二维码"这一态。
  //     · CFG_CONNECTING / CFG_DONE(配网对话框): 内容由 配网态 + SSID + 成败 决定(s_cfgOk 仅 DONE 有效)。
  const bool btInactive = s_btEverConnected && (!NimBLEDevice::isInitialized() || !s_phoneSubscribed);
  std::string sig;
  if (cfgState == CFG_IDLE) {
    sig = std::string("IDLE|") + (btInactive ? "BTOFF" : buildQrPayload(DeviceUtils::getSerialNumber(), appendWifiReset_));
  } else {
    const bool done = (cfgState == CFG_DONE);
    const char* okStr = done ? (s_cfgOk.load(std::memory_order_acquire) ? "1" : "0") : "?";
    sig = std::string("DLG|") + std::to_string(cfgState) + "|" + s_cfgSsid + "|" + okStr;
  }
  // 已至少画过一帧 且 本帧签名与上帧相同 => 界面内容没变, 整帧(绘制 + 推屏)全部跳过, 屏幕保持原样、不黑闪。
  if (everRendered_ && sig == lastRenderedSig_) {
    return;
  }
  lastRenderedSig_ = std::move(sig);
  everRendered_ = true;

  if (cfgState == CFG_IDLE) {
    // ── 等待手机操作阶段: 用户截图(2026-08-22)布局 ──
    //   顶部: 两行编号步骤(左对齐)
    //   中部: Notes: 粗体标题 + 两条编号提示(左对齐, UI_12)
    //   下部: 二维码居中, 占剩余中部空间
    //   底部: 按键提示条
    //   [2026-08-24 按全局规范补回标题栏(GUI.drawHeader): 顶部标题 + 版本号 + 底部分隔线;
    //    内容区整体下移到标题栏之下, 二维码区域由 qrAreaTop 动态跟随, 不会与标题栏重叠]
    renderer.clearScreen();

    const auto metrics = UITheme::getInstance().getMetrics();
    const int pageWidth = renderer.getScreenWidth();    // Portrait 下为 552
    const int pageHeight = renderer.getScreenHeight();  // Portrait 下为 768
    const int sidePad = metrics.contentSidePadding;     // 20
    const int contentWidth = pageWidth - sidePad * 2;   // 512

    // ── 标题栏(参考 SystemUpdateActivity / OtherTransferActivity: GUI.drawHeader 画标题+分隔线) ──
    //   本页为手机扫码配网/传书页; 标题由构造参数 titleId_ 决定(默认 STR_PHONE_PAIRING=绑定设备; 重新配网入口传 STR_QR_RECONFIG_TITLE)。
    //   版本号仅在设置界面显示, 此处副标题置空。
    //   注意: tr(id) 宏会把实参硬拼成 "StrId::id", 只能接【字面枚举名】; titleId_ 是运行时 StrId 变量,
    //   故必须直接调 I18n::get(titleId_)(宏展开前的本体), 不能走 tr() 宏。
    GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                   I18n::getInstance().get(titleId_), nullptr);

    // ── 1) 步骤区(标题栏下方, 左对齐) ──────────────────────────────────────────
    // 标题字号与配网对话框一致(NOTOSANS_14), 显得主次分明; 不再走居中渲染, 因为截图里的步骤是整段左对齐。
    const int stepFont = NOTOSANS_14_FONT_ID;
    const int stepLineH = renderer.getLineHeight(stepFont);
    int cursorY = metrics.topPadding + metrics.headerHeight + 16;  // 标题栏下方起步, 不与标题栏/状态条撞

    // 步骤 1: Scan...
    // 作用: wrappedText(字体, 文本, 最大行宽, 最大行数) -> vector<string> 按词换行后逐行返回。
    //       步骤 1 字符少, 1 行; 步骤 2 较长, 可能 wrap 到 2 行, 故留 2 行预算。
    // [2026-10-31] 文案由构造参数 stepId_ 决定(绑定设备=原 STR_QR_STEP_SCAN; 重新配网=STR_QR_RECONFIG_STEP
    //   "手机扫描二维码重新配置新的网络信息")。stepId_ 是运行时变量, 须直接调 I18n::get()(tr 宏只能接字面枚举名)。
    {
      const auto stepLines = renderer.wrappedText(stepFont, I18n::getInstance().get(stepId_), contentWidth, 2);
      for (const auto& line : stepLines) {
        renderer.drawText(stepFont, sidePad, cursorY, line.c_str());
        cursorY += stepLineH;
      }
    }

    // ── 2) Notes 区(粗体标题 + 2 条编号提示) ──────────────────────────────────
    // [2026-10-31] 由构造参数 showNotes_ 控制: 重新配网页(false)整块删除"注意事项"标题 + 两条提示,
    //   步骤区与二维码之间仅留原 18px 段落间距, 二维码随 cursorY 上移取到更大绘制边长。
    if (showNotes_) {
    // block 间距: 让 Notes 区与步骤区有明显分隔(视觉上像新段落)
    cursorY += 18;

    const int notesHeaderFont = NOTOSANS_14_FONT_ID;
    const int notesListFont = UI_12_FONT_ID;
    const int notesHeaderLineH = renderer.getLineHeight(notesHeaderFont);
    const int notesListLineH = renderer.getLineHeight(notesListFont);

    // Notes: 加粗(REGULAR 情况下默认也是非粗, 用 BOLD 加重 header 区分)
    {
      const auto headerLines = renderer.wrappedText(notesHeaderFont, tr(STR_QR_NOTES_HEADER), contentWidth, 1);
      for (const auto& line : headerLines) {
        renderer.drawText(notesHeaderFont, sidePad, cursorY, line.c_str(), true, EpdFontFamily::BOLD);
        cursorY += notesHeaderLineH;
      }
    }

    // 2 条编号提示: 每条 wrap 后, 首行加 "1. " 编号/继续行做"   "缩进对齐(保持编号视觉在左侧)
    {
      const char* items[] = {
          tr(STR_QR_NOTES_PLACEMENT),
          tr(STR_QR_NOTES_FALLBACK),
      };
      constexpr int numItems = sizeof(items) / sizeof(items[0]);
      for (int i = 0; i < numItems; ++i) {
        // 编号提示首行绘制时带 "1. " 前缀、续行带 "   " 缩进, 故 wrap 宽度须扣除首行前缀所占,
        // 否则首行绘制时整体右移会溢出 contentWidth。续行缩进更窄, 用 "1. " 宽度做预算最稳妥。
        const int itemPrefixW = renderer.getTextWidth(notesListFont, "1. ");
        const int wrapW = contentWidth - itemPrefixW > 0 ? contentWidth - itemPrefixW : contentWidth;
        const auto wrapped = renderer.wrappedText(notesListFont, items[i], wrapW, 3);
        bool firstLine = true;
        for (const auto& line : wrapped) {
          // 用 std::string 拼接: 避免栈分配 snprintf 对长行截断的隐患
          std::string out = firstLine ? (std::to_string(i + 1) + ". " + line) : std::string("   ") + line;
          renderer.drawText(notesListFont, sidePad, cursorY, out.c_str());
          cursorY += notesListLineH;
          firstLine = false;
        }
        // 条目之间留 4px 间距, 让列表呼吸感更好但不至于膨胀太多
        cursorY += 4;
      }
    }
    }  // end if (showNotes_) — 重新配网页跳过整块 Notes, cursorY 停在步骤区末尾

    // ── 3) 二维码(占据步骤+Notes 与底部 ButtonHint 之间的全部剩余空间, 居中正方形) ──
    const int hintsTop = pageHeight - metrics.buttonHintsHeight;  // 768 - 40 = 728
    const int qrAreaTop = cursorY + 24;                           // 文字区与 QR 之间再留一块间距
    const int qrAreaHeight = hintsTop - qrAreaTop - 12;           // 留 12px 边距避免压到 ButtonHint
    // 三者取最小做边长: 内容宽(左右不越界)、剩余高(上下不越界)、kQrMaxSide(版面上限)。
    const int qrSide = std::min({contentWidth, qrAreaHeight, kQrMaxSide});
    // 守卫: 说明文字太多撑到底部时 qrAreaHeight 可能是负数, qrSide 为负会让 drawQrCode 算错像素位置
    // → 宁可不画二维码也不画错。btInactive 分支保留, 用于手机断开时改显示提示文案。
    // [2026-10-20] btInactive 已在 render() 函数顶部统一计算(与内容签名共用同一变量), 此处直接复用, 不再重复声明(避免 -Wshadow)。
    if (btInactive) {
      // 二维码区域居中显示英文提示(白底黑字): 蓝牙已关闭/断开, 需重新打开本界面以重新配置。
      const char* btMsg = tr(STR_BLUETOOTH_OFF);
      const int msgFont = UI_12_FONT_ID;
      const auto msgLines = renderer.wrappedText(msgFont, btMsg, qrSide > 0 ? qrSide - 16 : contentWidth, 3);
      const int lineH = renderer.getLineHeight(msgFont);
      const int areaY = qrSide > 0 ? qrAreaTop + (qrAreaHeight - qrSide) / 2 : qrAreaTop;
      const int areaH = qrSide > 0 ? qrSide : qrAreaHeight;
      int msgY = areaY + (areaH - static_cast<int>(msgLines.size()) * lineH) / 2;
      for (const auto& line : msgLines) {
        renderer.drawCenteredText(msgFont, msgY, line.c_str());
        msgY += lineH;
      }
    } else if (qrSide > 0) {
      const Rect qrBounds((pageWidth - qrSide) / 2, qrAreaTop + (qrAreaHeight - qrSide) / 2, qrSide, qrSide);
      const std::string& serial = DeviceUtils::getSerialNumber();
      // 作用: buildQrPayload(serial, appendWifiReset_) -> std::string, 拼接区域后缀(":0"=国外 / ":1"=国内)
      //       + 机型号后缀("m3"=3.98" / "m4"=4.2", 见 buildQrPayload) + 可选 ":wifiReset" 后缀(appendWifiReset_ 置位时);
      //       二维码内容形如 "<serial>:0:m3" / "<serial>:1:m4", 或重新配网入口的 "<serial>:0:m3:wifiReset"。
      //       手机扫码配对协议完全未改(逻辑/连网/推送全流程一致), ":wifiReset" 仅作 App 侧"需重置网络后重配"标识。
      const std::string qrPayload = buildQrPayload(serial, appendWifiReset_);
      // 作用: 打印最终二维码载荷(含区域 + 机型号后缀), 供排查"扫码配对走错机型/区域"类问题;
      //       机型号段 ":m3"(3.98") / ":m4"(4.2") 直接体现在 qrPayload 末尾, 一眼可辨。
      //       用 LOG_INF(而非 DBG)确保默认编译/串口日志可见(Debug 级常被过滤)。
      LOG_INF(TAG, "VRCode qrPayload:%s  (m3=3.98in / m4=4.2in)", qrPayload.c_str());
      QrUtils::drawQrCode(renderer, qrBounds, qrPayload);
    }

    // ── 4) 底部按钮提示 ────────────────────────────────────────────────────────
    // 作用: mapLabels(back, confirm, previous, next) 按当前机型的物理按键顺序把四个语义标签重排成 btn1..btn4,
    //       这样同一份代码在按键布局不同的板子上都能对上位置。本页只需要"返回", 其余三个传空串。
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

    renderer.displayBuffer();  // 关键: 把 frameBuffer 推到 SSD1680，画面才能真正跳转
    return;
  }

  // ── 配网对话框阶段(CONNECTING / DONE): 居中画一个带边框的状态清单对话框, 覆盖二维码页 ──
  //   布局(用户指定 v5, 2026-09-09): 标题 "Wi-Fi Setup" + 分隔线1 + 固定首行 "Connecting to \"<SSID>\" Wi-Fi.."
  //     + 分支1 "Wi-Fi connected."(圆点实心=成功)及其附属 "Wi-Fi info saved."
  //     + 分支2 "Connection failed"(圆点实心=失败)及其附属 "Please check Wi-Fi password and signal."
  //     + 分隔线4 + 底部 "Press Back to continue"(CONNECTING 也常显, 提示随时可退出)。
  //   v5 改动: 删除 Connecting/Connection failed 之间的【分隔线2 + 分隔线3】(用户 09-09 要求);
  //           "Press Back to continue" 改为常显(原仅 DONE), 分隔线4 跟着常显以保持视觉块完整;
  //           底部按键提示条仍仅 DONE 显示, 不抢 CONNECTING 期间的 Back 键。
  //   两分支的附属提示【始终同时显示】(v4: 不再等选中才刷新), 当前激活分支由圆点实心/空心表达。
  renderer.clearScreen();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();

  const bool done = (cfgState == CFG_DONE);
  const bool ok = s_cfgOk.load(std::memory_order_acquire);  // 仅 done 时有效: true=连网成功

  // 第一固定行: 正在连接哪个 SSID(所有态都显示, IDLE 不会进本分支故 s_cfgSsid 必已写入)
  //   完整行 = kConnectingPrefix + <SSID> + kConnectingSuffix。
  //   [2026-09-09 用户要求] SSID 最长 32 字符(802.11 上限), 长名直接拼接会把整行撑出对话框边框。
  //   故这里只声明前后缀, 真正的拼接推迟到 boxW/innerPad 算出之后: 先按
  //   "可用宽 - 前后缀实宽" 单独截断 SSID, 再拼回整行 —— 既保证整行不越框, 又保留
  //   Connecting to "..." Wi-Fi.. 的完整结构(而不是把尾部的 Wi-Fi.. 一起砍掉)。
  // 前后缀改为走 i18n(tr), 各语言可本地化; 原硬编码英文会导致非英文语言下仍显示 "Connecting to"。
  // 注: SSID 是动态插入在前后缀之间的, 故拆成 prefix/后缀两个 key, 由下方拼接(见 line 956)。
  const char* kConnectingPrefix = tr(STR_WIFI_CONNECTING_PREFIX);
  const char* kConnectingSuffix = tr(STR_WIFI_CONNECTING_SUFFIX);

  const char* branch1Text = tr(STR_WIFI_CONNECTED_OK);
  const char* branch2Text = tr(STR_CONNECTION_FAILED);
  const char* sub1Text = tr(STR_WIFI_INFO_SAVED);
  const char* sub2Text = tr(STR_PLEASE_CHECK_WIFI);
  const char* footerText = tr(STR_PRESS_BACK_CONTINUE);

  const int titleFont = NOTOSANS_14_FONT_ID;  // 标题字号(与改造前一致)
  const int lineFont = UI_12_FONT_ID;         // 分支行 / 首行
  const int subFont = UI_12_FONT_ID;          // 附属提示 / 底部提示
  const int titleH = renderer.getLineHeight(titleFont);
  const int lineH = renderer.getLineHeight(lineFont);
  const int subH = renderer.getLineHeight(subFont);

  // 对话框尺寸: 占屏 3/4 宽; 高度按内容预算累加(顶部留白 + 标题 + 分隔线 + 首行 + 分隔线 + 分支块 + 分隔线 + 分支块 + [底部])。
  const int boxW = pageWidth * 3 / 4;
  const int innerPad = 24;     // 框内上下留白
  const int sepThk = 2;        // 分隔线粗细
  const int titleToSep = 20;   // 标题底到分隔线1
  const int sepToText = 18;    // 分隔线到下一文本块
  const int blockGap = 24;     // 文本块到下一分隔线
  const int sepToBranch = 22;  // 分隔线到分支块顶部
  const int lineToSub = 12;    // 分支文字到其附属提示
  const int dotR = 7;          // 圆点半径
  const int dotToText = 12;    // 圆点中心列到文字列的水平间距

  // ── 高度预算(纯累加, 与下方绘制用同一套增量) ──
  //   v5(2026-09-09): 删除分隔线2/3 + footer 常显。整体高度变小, 对话框更紧凑。
  int contentH = innerPad;
  contentH += titleH + titleToSep + sepThk + sepToText + lineH;  // 标题 + 分隔线1 + 首行
  contentH += blockGap + (lineH + lineToSub + subH);             // 分支1块(v5: 无分隔线2)
  contentH += blockGap + (lineH + lineToSub + subH);             // 分支2块(v5: 无分隔线3)
  contentH += blockGap + sepThk + sepToText + subH;               // 分隔线4 + 底部提示(v5: 常显)
  contentH += innerPad;                                                       // 底部留白
  const int boxH = contentH;
  const int boxX = (pageWidth - boxW) / 2;
  const int boxY = (pageHeight - boxH) / 2;

  // ── 文本宽度护栏(2026-09-09): 所有文本先按可用宽度截断再绘制, 保证不越出对话框边框 ──
  const int maxTextW = boxW - 2 * innerPad;  // 框内左右各留 innerPad 后, 一行可用的最大像素宽
  // 作用: GfxRenderer::truncatedText(fontId, text, maxWidth, style) -> std::string
  //   超出 maxWidth 时按 UTF-8 字符边界逐字回退并追加省略号(U+2026); 未超宽则原样返回。
  //   (同步用于 BaseTheme/LyraTheme 的列表项, 行为一致)
  auto fit = [&](int fontId, const char* text, int maxW) {
    return renderer.truncatedText(fontId, text, maxW, EpdFontFamily::REGULAR);
  };
  // 分支行起点被"圆点直径 + 间距"右移, 可用宽相应减少, 否则长句子会顶到右边框。
  const int branchMaxW = maxTextW - (dotR * 2 + dotToText);

  // 首行拼接: 只让 SSID 部分参与截断, SSID 可用宽 = 整行可用宽 - 前后缀实宽。
  const std::string ssidText = s_cfgSsid.empty() ? std::string("...") : s_cfgSsid;
  const int ssidMaxW = maxTextW - renderer.getTextWidth(lineFont, kConnectingPrefix) -
                       renderer.getTextWidth(lineFont, kConnectingSuffix);
  std::string connectingLine = kConnectingPrefix;
  connectingLine += (ssidMaxW > 0) ? fit(lineFont, ssidText.c_str(), ssidMaxW) : std::string("...");
  connectingLine += kConnectingSuffix;

  // 画框(白底 + 黑边框)
  renderer.fillRect(boxX, boxY, boxW, boxH, false);
  renderer.drawRect(boxX, boxY, boxW, boxH, 2, true);

  // 圆点绘制辅助: 中点圆算法, filled=true 实心(横线填充) / false 空心(仅圆周像素)。
  //   框为黑(state=true), 圆点同样画黑; e-ink 仅黑白, 故未激活分支靠"空心"而非灰度表达。
  auto drawDot = [&](int cx, int cy, bool filled) {
    int d = 1 - dotR;
    int dx = 0, dy = dotR;
    while (dx <= dy) {
      if (filled) {
        renderer.drawLine(cx - dx, cy - dy, cx + dx, cy - dy, 1, true);
        renderer.drawLine(cx - dx, cy + dy, cx + dx, cy + dy, 1, true);
        renderer.drawLine(cx - dy, cy - dx, cx + dy, cy - dx, 1, true);
        renderer.drawLine(cx - dy, cy + dx, cx + dy, cy + dx, 1, true);
      } else {
        renderer.drawPixel(cx + dx, cy + dy, true);
        renderer.drawPixel(cx - dx, cy + dy, true);
        renderer.drawPixel(cx + dx, cy - dy, true);
        renderer.drawPixel(cx - dx, cy - dy, true);
        renderer.drawPixel(cx + dy, cy + dx, true);
        renderer.drawPixel(cx - dy, cy + dx, true);
        renderer.drawPixel(cx + dy, cy - dx, true);
        renderer.drawPixel(cx - dy, cy - dx, true);
      }
      if (d < 0) { d += 2 * dx + 3; }
      else { d += 2 * (dx - dy) + 5; --dy; }
      ++dx;
    }
  };

  int y = boxY + innerPad;  // y = 当前绘制块顶部(与 drawText/drawCenteredText 的 y=顶部语义一致)
  // 标题(居中加粗)
  renderer.drawCenteredText(titleFont, y, tr(STR_WIFI_SETUP), true, EpdFontFamily::BOLD);
  y += titleH + titleToSep;
  // 分隔线1
  renderer.drawLine(boxX + innerPad, y + sepThk / 2, boxX + boxW - innerPad, y + sepThk / 2, sepThk, true);
  y += sepThk + sepToText;
  // 首行(居中): connectingLine 已按可用宽截断; 再套一层 fit 作兜底(仅在极端窄屏下才会二次截断)。
  renderer.drawCenteredText(lineFont, y, fit(lineFont, connectingLine.c_str(), maxTextW).c_str(), true,
                            EpdFontFamily::REGULAR);
  y += lineH + blockGap;
  // 分支1 "Wi-Fi connected."(成功 DONE → 实心; v5: 无分隔线2)
  {
    const int topY = y;
    const int dotCx = boxX + innerPad + dotR;
    const int dotCy = topY + lineH / 2;
    drawDot(dotCx, dotCy, done && ok);
    const int textX = dotCx + dotR + dotToText;
    renderer.drawText(lineFont, textX, topY, fit(lineFont, branch1Text, branchMaxW).c_str(), true,
                      EpdFontFamily::REGULAR);
    renderer.drawText(subFont, textX, topY + lineH + lineToSub, fit(subFont, sub1Text, branchMaxW).c_str(),
                      true, EpdFontFamily::REGULAR);
  }
  y += lineH + lineToSub + subH + blockGap;
  // 分支2 "Connection failed"(失败 DONE → 实心; v5: 无分隔线3)
  {
    const int topY = y;
    const int dotCx = boxX + innerPad + dotR;
    const int dotCy = topY + lineH / 2;
    drawDot(dotCx, dotCy, done && !ok);
    const int textX = dotCx + dotR + dotToText;
    renderer.drawText(lineFont, textX, topY, fit(lineFont, branch2Text, branchMaxW).c_str(), true,
                      EpdFontFamily::REGULAR);
    renderer.drawText(subFont, textX, topY + lineH + lineToSub, fit(subFont, sub2Text, branchMaxW).c_str(),
                      true, EpdFontFamily::REGULAR);
  }
  y += lineH + lineToSub + subH + blockGap;
  // 分隔线4(v5: 常显, 与 footer 绑定, 保持视觉块完整)
  renderer.drawLine(boxX + innerPad, y + sepThk / 2, boxX + boxW - innerPad, y + sepThk / 2, sepThk, true);
  y += sepThk + sepToText;
  // 底部提示(v5: 常显, CONNECTING 阶段也提示用户随时可 Back 退出)
  renderer.drawCenteredText(subFont, y, fit(subFont, footerText, maxTextW).c_str(), true,
                            EpdFontFamily::REGULAR);
  // 底部按键提示条(仍仅 DONE 显示: CONNECTING 期间不抢 Back 键, 留给上层返回路径; 按键本身在 CONNECTING 也可生效)
  if (done) {
    // [2026-10-09] 失败态确认键显示"重试"(tr(STR_RETRY): 重试 / Retry / 再試行), 与 loop() 里的
    //   重试分支配对; 成功态确认键留空(已连上无需重试), 仅 Back 返回主界面。
    const char* confirmLabel = ok ? "" : tr(STR_RETRY);
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), confirmLabel, "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }

  renderer.displayBuffer();
}

void VRCodeActivity ::onExit() {
  // [导航记录 2026-09-22 解耦] 离开本页时把 navPath 改写为调用方在构造时传入的"返回目标"
  //   (returnNavPath_ / returnListIndex_), 而非写死 kNavSettings: "最后所在界面=VRCode" 的语义仅在
  //   【停留在本页期间】成立, 一旦退出就不再是 VRCode。① 防止"退出驱动的重启"被 kNavVrCode 分支拽回本页
  //   形成死循环; ② 让退出驱动的软重启回到"上一个页面"并定位到 listIndex(如设置列表的 Scan QR 项),
  //   该上一页由调用方决定(本类不感知), 彻底解耦。NimBLE 建栈失败发生在 startBleStack/loop(仍在页内、
  //   onExit 未执行), navPath 保持 vr_code -> 路由块正常重进本页(与 reopnT==2 精确语义一致)。
  recordNavigation(returnNavPath_, returnListIndex_);
  // 作用: 离开配对页时【完整拆除 BLE】(停广播 → 断开手机 → deinit(true) 释放 BT 控制器内存 → 删 cb)。
  //       旧实现调 stopBluetooth() 只停广播不 deinit, 意图是避开"直接 deinit 而手机仍连 → 删 client 崩溃
  //       (InstrFetchProhibited)"的坑; 但副作用是 BLE 协议栈(~45KB 内部 SRAM)一直驻留, 退出后 DRAM free
  //       卡在 47.6KB 不再回升(用户日志里"退出 VR 后 free 不增加")。这里改调 stopBluetoothFull(): 它已按
  //       安全顺序(先断手机再 deinit(true))规避了旧崩溃, 又能真正把内存还回去, 使 free 回到 ~110KB。
  stopBluetoothFull();
  WiFi.mode(WIFI_OFF);  // [参考 PhonePushActivity::onExit] 离开即关射频省电(worker 也可能已关, 此处幂等兜底)
  Activity::onExit();

  // [2026-11-09 黑基准差分] 先退出黑基模式(无条件调, 幂等): 必须在下方 ensurePrevFrameBuffer/
  //   clearToBlack 两段式黑刷/GUI.drawPopup 兜底任何推屏之前 —— 两段式 Pass1 依赖"prevFb=全白
  //   基准 + 全黑画布"的常规差分路径, 黑基开着时该推屏会走黑基分支(拿黑台账差分), 基准错位;
  //   兜底 toast 推屏同理。关闭后恢复驱动"prev==nullptr 写全白"默认语义, 下一屏 clearToBlack
  //   + forceFullClearNext 两遍满强度 GC 完成白底重建(与电脑/手机/热点传输/升级界面 onExit 一致)。
#ifdef FLASH_SOFT_DU
  // [2026-11-10 黑基常开化] 黑基为全局默认, 退出【不关】(下一页无缝衔接黑基差分); 下方
  //   ensure + clearToBlack 两段式白底重建块整体跳过: ① ensure 黑基下恒 true 不分配, 无失败
  //   即无 silentRestart 路径; ② clearToBlack 置 _forceBlackScreen, 黑基分支根本不消费它(会
  //   泄漏到之后的图像豁免页, 突然推一帧全黑画布) —— 两段式本就是 _prevFb 差分体系专用的
  //   白底重建手段, 黑基下无意义。幂等回收一次 _prevFb 作防御(理应为 null), 会话标志复位。
  display.releasePrevFrameBuffer();
  prevFbReleased_ = false;
  prevFbReallocated_ = false;
#else
  display.setBlackBaseMode(false);

  // [e39p1 低内存救急 2026-09-08] 恢复被临时释放的差分基准帧缓冲 _prevFb(与 CloudBookDownloadActivity::onExit 同机制)。
  //   关键: 重建出来的 _prevFb 内容是全白, 与面板上残留的配对页画面并不一致, 必须再强制一次全清,
  //   否则下一个界面(主页)会残留 VR 页文字。若期间渲染曾把它重建为全白, ensure 幂等返回 true,
  //   此处仍补一次全清预约。ensure 失败 = 堆已碎片/不足, 软重启整理(参考 CloudBookDownloadActivity)。
  //   [2026-11-06 两段式黑刷实验] 全清预约改 clearToBlack() + forceFullClearNext() 组合:
  //   Pass1(_forceBlackScreen, FreeInkDisplay.cpp:763): 下一次 displayBuffer 先推全黑画布
  //     (帧缓冲填 0x00 + _prevFb 填 0xFF 白基准 → 全像素走 LUT_GC 的 WB 组满强度黑驱 24 帧),
  //     面板历史(残影)全部物理归零; Pass2(_forceFullClear): 再以 GC 全清(白基准→内容)画下一界面。
  //   对比原 forceSoftClearNext()(LUT_SOFT 白闪, 无 seat, 清力弱): 本组合两遍都是满强度 GC,
  //     代价 = 切换过渡 ~2×880ms + 临时 malloc 52KB(_forceBlackScreen 的暂存缓冲, 失败自动退化单遍)。
  //   目的: 验证"两段式真清屏"能否根治残影(白闪/单遍 GC 均留痕的对照实验)。
  if (prevFbReleased_ || prevFbReallocated_) {
    if (display.ensurePrevFrameBuffer()) {
      display.clearToBlack();        // 作用: 置 _forceBlackScreen, 下一次 displayBuffer 先推全黑画布(WB 黑驱)
      display.forceFullClearNext();  // 作用: 置 _forceFullClear+_forceGcNext, 黑画布之后 GC 全清画新界面内容
      LOG_DBG(TAG, "restored _prevFb, two-pass black clear armed (clearToBlack + forceFullClear)");
    } else {
      LOG_ERR(TAG, "failed to restore _prevFb (low memory)");
      // [2026-10-20] 软重启前弹"正在跳转"toast: 静默重启全程 ~2s 且期间屏幕保留旧画面, 先明示"正在切换",
      //   避免用户以为按键无响应/死机。作用: GUI.drawPopup(renderer, msg) —— 全 App 统一弹框样式(顶部居中小黑框),
      //   refresh 默认 true, 内部已 displayBuffer() 推屏, 无需再手动推。
      GUI.drawPopup(renderer, tr(STR_JUMPING));
      delay(1200);  // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏可见
      silentRestart();  // target=home, 不返回
      return;           // ESP.restart() 硬复位, 防御性收尾
    }
    prevFbReleased_ = false;
    prevFbReallocated_ = false;
  }
#endif
}
