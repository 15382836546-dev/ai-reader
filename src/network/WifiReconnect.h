#pragma once

#include <string>  // std::string（connectSavedWifiBlocking 新重载的 ssid/password 参数类型）

#include <activities/ActivityResult.h>  // 引入 WifiResult（WifiSelectionActivity 返回的连接结果，含 ssid/password）

// 【作用】WifiSelectionActivity 退出时(WifiSelectionActivity::onExit 调 WiFi.mode(WIFI_OFF))会关掉射频,
//   父界面返回后需自行把 Wi-Fi 重新拉起来才能继续干活。本函数用 WifiResult 携带的 ssid/password
//   (即用户本次实际连上的凭据——含"仅本次输入、未保存到 WIFI_STORE"的密码)做非阻塞 WiFi.begin(),
//   再阻塞轮询直到真正连上(WL_CONNECTED 且拿到非 0 IP)或超时。
//   阻塞期间用 delay(200)+yield()+resetTaskWatchdogIfSubscribed() 喂看门狗(与 main.cpp 的 CMD:NET 一致),
//   避免主循环(结果回调在 ActivityManager::loop 主循环里执行)卡住触发 task_wdt 重启。
// 【入参】wifi:      WifiSelectionActivity 返回的 WifiResult(含 ssid/password);
//        tag:       日志标签(如 "OTA"/"FONT"/"CLK"/"CAL"/"KOSync"/"OPDS"/"WEBACT");
//        timeoutMs: 总预算毫秒(默认 15000)。不重试: 只 begin 一轮, 单轮不足 30000ms 时抬到 30000ms
//                   ——即默认实际最坏 30s(2026-10-09 起; 旧行为是每 4s 打断重来、总 15s)。
//                   ⚠️ 本函数在【前台主线程】同步阻塞(8 个 Activity 的 startActivityForResult 回调
//                   直接调), 最坏会冻 UI 30s; 有喂狗不会 TWDT 重启, 但界面无响应。
// 【返回值】bool —— true=已连上(WL_CONNECTED 且拿到非 0 IP); false=超时或 ssid 为空(无法重连)。
//   注: 已连到目标 SSID 时直接复用(快速路径)。
//       2026-10-09 起重试策略改为: 每轮 begin 后【耐心等满单轮预算, 中途绝不打断】(不 disconnect、
//       不 re-begin), 等满 30s 仍失败即返回 false【不重试】, 由界面显示"重试"(tr(STR_RETRY),
//       中/英/日已齐全)让用户点确认键手动再连一次。旧策略每 4s 打断重来,
//       会把"慢但正常"的握手/DHCP 清掉, 反而永远连不上——详见 .cpp 内注释。
bool reconnectWifiFromWifiResult(const WifiResult& wifi, const char* tag, unsigned long timeoutMs = 15000);

// 【作用】从 WIFI_STORE 取已存凭据, 安全地(先同步扫描确认目标 AP 在范围, 避免"关联前"忙轮询饿死 IDLE0)
//   做非阻塞 WiFi.begin() + 阻塞轮询直到真正连上(WL_CONNECTED 且拿到非 0 IP)或超时。
//   与 PhonePushActivity::connectToSavedWifi 同思路, 但本函数是【阻塞】版, 设计给后台线程
//   (如 CloudBookDownloadActivity 的下载 worker pthread) 在需要时才自行联网用——
//   调用方进入本界面时已可能 WiFi.mode(WIFI_OFF) 关过射频, 故必须重新 WiFi.mode(WIFI_STA) 拉起协议栈。
//   关键: 先扫描确认 SSID 可见才 begin; AP 不在范围直接返回 false, 从源头避免
//   "AP 不可达→wifi 任务在关联前持续全信道扫描+关联重试→占满 CPU0→IDLE0 喂不上 Task Watchdog→重启"
//   (症状: task_wdt: CPU 0: wifi)。阻塞期间 delay(200)+yield()+resetTaskWatchdogIfSubscribed() 喂看门狗。
// 【入参】tag:       日志标签(如 "CloudDL");
//        timeoutMs: 总预算毫秒(默认 20000)。不重试: 只 begin 一轮, 单轮不足 30000ms 时抬到 30000ms
//                   ——即默认实际最坏 30s(2026-10-09 起; 旧行为是每 4s 打断重来、总 20s)。
// 【返回值】bool —— true=已连上(WL_CONNECTED 且非 0 IP); false=无凭据/AP 不在范围/超时。
bool connectSavedWifiBlocking(const char* tag, unsigned long timeoutMs = 20000);

// 【作用】用调用方已在【主线程】解析好的 ssid/password 做非阻塞 WiFi.begin() + 阻塞轮询直到连上或超时。
//   与 connectSavedWifiBlocking(tag, timeoutMs) 逻辑完全一致, 但【不调用 WIFI_STORE.load()】(凭据由调用方从 NVS 解析好传入, 本函数不碰存储)——
//   凭据由调用方在主线程从 SD 卡载入并传入, 本重载完全不碰 FATFS, 可安全用于后台 pthread worker,
//   避免多线程并发触碰 SD 卡导致 FATFS/堆损坏(典型症状: Guru Meditation LoadStoreAlignment 崩溃)。
//   内部仍: 扫描先行确认 AP 在范围(避免"关联前"忙轮询饿死 IDLE0 → task_wdt) + setAutoReconnect(false)
//   + delay(200)/yield()/resetTaskWatchdogIfSubscribed() 喂看门狗。
// 【入参】ssid/password: 调用方在主线程从 WIFI_STORE 解析并传入的明文凭据(worker 内只读, 不碰 SD);
//        tag:            日志标签(如 "CloudDL");
//        timeoutMs:      总预算毫秒(默认 20000)。不重试: 只 begin 一轮, 单轮不足 30000ms 时抬到 30000ms
//                        ——即默认实际最坏 30s(2026-10-09 起)。
// 【返回值】bool —— true=已连上(WL_CONNECTED 且非 0 IP); false=ssid 空/AP 不在范围/超时。
//   注: 已连到目标 SSID 时直接复用(快速路径)。
//       2026-10-09 起重试策略改为: 每轮 begin 后【耐心等满单轮预算, 中途绝不打断】(不 disconnect、
//       不 re-begin), 等满 30s 仍失败即返回 false【不重试】, 由界面显示"重试"(tr(STR_RETRY),
//       中/英/日已齐全)让用户点确认键手动再连一次。旧策略每 4s 打断重来,
//       会把"慢但正常"的握手/DHCP 清掉, 反而永远连不上——详见 .cpp 内注释。
bool connectSavedWifiBlocking(const std::string& ssid, const std::string& password,
                              const char* tag, unsigned long timeoutMs = 20000);

// ─────────────────────────────────────────────────────────────────────────────
// 【作用】Wi-Fi 延迟关闭(keep-alive)管理：把"关闭 Wi-Fi"从【立即】改为【延迟 + 可取消】，
//   专治"退出某联网界面→立刻再进入"时 Wi-Fi 刚关又被开的电量/时间浪费。
//   模型：任何"需要联网"的入口(connectSavedWifiBlocking 发起连接前 / 界面 onEnter)调用 wifiRequestActive()
//         取消待关闭；任何"用完"的出口调用 wifiScheduleDeferredOff(ms) 排定一个宽限期关闭；
//         主循环每轮调 wifiKeepAliveTick()，宽限期内无新激活请求才真正 WiFi.mode(WIFI_OFF)。
//   三个函数均为线程安全(std::atomic 保护状态), 可从主线程或后台 pthread worker 调用。
//   默认宽限期建议 30000ms(30 秒)——覆盖"退出→秒级再进入"与"浏览列表→点开下载"的衔接。
// ─────────────────────────────────────────────────────────────────────────────

// 【作用】标记"Wi-Fi 仍需保持开启"，取消任何待执行的延迟关闭。
//   典型调用点：进入需要联网的界面时、connectSavedWifiBlocking 发起连接前。
//   本质：把 g_wifiOffAtMs 清零，使 wifiKeepAliveTick 不再触发关闭。
// 【入参】无。【返回值】无。
void wifiRequestActive();

// 【作用】排定一个延迟关闭 Wi-Fi 的任务(若已排定则刷新为 now+delayMs)。
//   宽限期内若再次调用 wifiRequestActive()，则取消关闭；到点且无新激活才真正关闭。
// 【入参】delayMs —— 宽限毫秒数(如 30000 = 30 秒)。【返回值】无。
void wifiScheduleDeferredOff(unsigned long delayMs);

// 【作用】周期性调用(主循环每轮)，检查延迟关闭计时是否到期；到期且无新激活请求则真正关闭 Wi-Fi。
//   仅当 WiFi.getMode()!=WIFI_OFF 时才发 mode(WIFI_OFF)(幂等)；随后清零计时。
//   线程安全(见本段说明)。务必在主线程/loopTask 调用，不要在后台 pthread 里调(后台只负责排定)。
// 【入参】无。【返回值】无。
void wifiKeepAliveTick();
