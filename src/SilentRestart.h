#pragma once

// ESP.restart() with an RTC_NOINIT flag that survives the reboot, so setup()
// skips the boot splash and routes straight to a destination. Used to clear
// heap fragmentation accumulated during a wifi session.

void silentRestart(bool skipBlackFlash = false);  // home screen; 重启前默认 blackFlashBeforeRestart() 黑刷清残留; skipBlackFlash=true 时跳过(SettingsActivity 弹 toast 后调用, 让 toast 作最后一帧)
void silentRestartToReader();  // currently-open EPUB (APP_STATE.openEpubPath)
// Phone Transfer (QR/web) screen; triggered by the web-server low-heap gate.
// reason: short description written to the RTC log ring before rebooting.
// Restart-budget guard (max consecutive reboots, reset after stable uptime) is built in.
void silentRestartToPhoneTransfer(const char* reason);

// [2026-09-14 VRCode BLE 失败重启] VRCodeActivity 的 NimBLE 建栈成功后调用: 清零
// "VR BLE 失败重启"预算计数(main.cpp 的 RTC_NOINIT vrBleRestartCount)。预算只统计【连续】
// 失败重启 —— 建栈成功说明堆已恢复, 计数归零; 下次再失败从 1 重新数, 不会累积误伤。
void vrcodeBleRestartBudgetReset();

// [2026-09-14 传书页低堆重启] PhoneTransfer / CrossPointWebServer(Computer Transfer、
// Other Transfer 流程) 的 Web 服务启动成功后调用: 清零"传书低堆重启"预算计数(main.cpp 的
// RTC_NOINIT transferRestartCount)。type=3/4/5 共用该预算(连续超 TRANSFER_RESTART_MAX 次
// 退回主页); 服务起来说明堆已恢复, 计数归零, 下次再不足从 1 重新数。
void transferRestartBudgetReset();

// [2026-10-23 EPUB 构建 OOM 重启] EpubReaderActivity 的分段构建被 OOM abort guard 拒绝
//   (堆碎片化, largest < 14KB, 2026-11-25 从 16KB 降档)时调用 consume: 预算未耗尽则静默重启
//   回本书(重启后堆全新, 构建必然有头寸), 连续超过预算退化为原地深度释放+重试一次(仍失败
//   才弹窗)防死循环; 本次构建铺出 ≥1 页后 reset 清零 [2026-11-25 放宽: 原"整章完整完成才
//   清零"过苛, 增量构建几乎总以 suspend 收尾整天不清零](预算只统计连续失败)。
bool readerBuildRestartBudgetConsume();  // false = 预算耗尽, 调用方不得重启
void readerBuildRestartBudgetReset();    // 构建铺出 ≥1 页(恢复成功)后清零

// [2026-10-26 TXT 索引构建借帧重启] TxtReaderActivity 开书建索引需借出 _prevFb(52KB)才能建完时,
//   构建完成后(索引已 eofReached_=1 落盘)立即静默重启重开本书(重启后堆全新、命中完整缓存不再借帧)。
//   防"重开→又借→又重启"死循环: 连续超过 TXT_BUILD_RESTART_MAX 次退化为回主页; 命中完整缓存(重开成功)
//   时 txtBuildRestartBudgetReset() 清零(预算只统计连续失败)。reset 清零。
void txtBuildRestartBudgetReset();    // 重开成功(命中完整缓存)后清零

// [2026-11-03 U 盘静默重启] UsbDiskTransferActivity 的会话【正常退出】(onExit, Back 键干净收尾)
//   后调用: 清零"U 盘静默重启"预算计数(main.cpp 的 RTC_NOINIT usbDiskRestartCount)。
//   预算统计【连续】异常重启 —— ① 低堆闸门(largest<8KB)重启重进失败; ② 会话中途崩溃(WDT/OOM)
//   被 navPath==kNavUsbDisk 拽回 U 盘后又崩。正常退出说明会话完整走完, 计数归零;
//   下次再异常从 1 重新数, 不会累积误伤。连续超 USB_DISK_RESTART_MAX 次路由回主页防死循环。
void usbDiskRestartBudgetReset();

// [导航记录 2026-09-20] 静默重启恢复用: 记录"重启前最后所在界面路径"与(若为列表)选中项索引。
//   路径常量(随其它界面陆续接入而扩展):
constexpr char kNavHome[] = "home";                                // 主页(HomeActivity)
constexpr char kNavSettings[] = "settings";                        // 设置列表(SettingsActivity)
constexpr char kNavComputerTransfer[] = "computer_transfer";       // 电脑传书(CrossPointWebServerActivity, computerTransferEntry)
constexpr char kNavVrCode[] = "vr_code";                           // VRCode 配对页(VRCodeActivity, 扫码绑定/传书)
constexpr char kNavUsbDisk[] = "usb_disk";                         // U 盘传书(UsbDiskTransferActivity, [2026-11-03] 低堆闸门静默重启重进 + 会话中途崩溃恢复)
constexpr int kNavPathMaxLen = 32;  // RTC_NOINIT 路径缓冲区长度(含结尾 '\0')

// 【作用】记录当前界面路径 + 列表选中索引, 供静默重启后恢复(见 main.cpp 路由块)。
//       路径语义见上方 kNav* 常量; index 为该界面是列表时的 0-based 选中索引, 非列表/无选中传 -1。
// 【入参】path —— 界面路径常量(如 kNavComputerTransfer); index —— 列表选中项索引(-1=非列表)。
// 【返回值】无(void); 写入 RTC_NOINIT 全局 navPath / navIndex(掉电丢失, 静默重启保留)。
void recordNavigation(const char* path, int index = -1);

// [2026-11-10 传输入口修复] 【作用】清空导航记录(navPath 清空 / navIndex 置 -1)。
//   用于"先写 reopen type 再静默重启"的入口(设置→传输方式的手机/电脑/热点传书三分支):
//   不清的话 setup() 静默重启路由会先命中 navPath==kNavSettings 分支回设置列表,
//   reopen type=3/4/5 的直进分支被抢跑 —— 实测现象 = 点"手机传书"黑刷重启后回到设置页。
// 【入参】无。 【返回值】无(void)。
void clearNavigationRecord();
