#include "UsbDiskTransferActivity.h"

#include <Arduino.h>          // (占位：保持与其它 Activity 一致的头顺序；本文件未直接用其符号)
#include <EpdFontFamily.h>    // EpdFontFamily::REGULAR：drawCenteredText 的字体样式参数
#include <GfxRenderer.h>      // renderer.clearScreen()/drawCenteredText()/getScreenHeight()/getLineHeight()/displayBuffer()
#include <I18n.h>             // tr(STR_*)：取当前语言文案

#include "fontIds.h"          // UI_12_FONT_ID（本界面宿主字体：拉丁 12pt，CJK 经 fallbackFontMap_ 自动回退
                              //   14pt）；NOTOSANSSC_UI_14_FONT_ID（main.cpp:880 注册的 flash CJK 14pt，仅用于
                              //   uiLineHeight() 取中文真实行高；注意 NOTOSANSSC_UI_16 只有 ID 定义、从未
                              //   insertFont，画了会没字，禁用）
#include "SDCardManager.h"    // SdMan：blockDevice()/suspendForUsb()/resumeFromUsb()（见 SDCardManager.h）
#include "SilentRestart.h"    // [2026-11-03] recordNavigation()/kNavUsbDisk/kNavSettings：静默重启恢复路由；
                              //   silentRestart()：低堆闸门触发时静默重启(置 RTC 标志+黑刷+ESP.restart)
#include <esp_heap_caps.h>    // [2026-11-03] heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)：低堆闸门取最大连续空闲块

#include <cstdio>             // vsnprintf/snprintf：格式化 SD 诊断日志行
#include <cstdarg>            // va_list/va_start/va_end：usbDiskLog 变参
#include <cstring>            // memcpy/memmove：RTC 环形缓冲的追加/丢最旧
#include <algorithm>          // std::min：日志行长度裁剪

#if FREEINK_CAP_USB_MSC
// [2026-11-02 诊断] TinyUSB 设备栈原始状态查询（libarduino_tinyusb.a usbd.c 导出的真函数,
//   语义见 usbd.h:107-112: connected=总线上见过复位; mounted=主机已 SET_CONFIGURATION）。
//   ⚠️ tud_ready 在本 TinyUSB 版本是 usbd.h:119 的【头文件内联函数】(带函数体, 未编进 .a),
//   extern 声明会链接报 undefined reference —— 不能用; 诊断只打 connected/mounted 两项, 信息足够。
extern "C" bool tud_connected(void);
extern "C" bool tud_mounted(void);
#endif

// ---------------------------------------------------------------------------
// [2026-11-03 崩溃可捕获化] SD 卡日志：U 盘模式期间 CDC 串口与 MSC 共用同一 USB 设备栈，
//   一旦进入 U 盘会话 CDC 即掉线，串口日志拉不到。本会话生命周期事件采用【双缓冲】: 一份存普通 RAM
//   (g_usbDiskLog, 本次完整会话, 干净退出时全量落盘), 一份镜像进 RTC_NOINIT 环形尾部(g_usbDiskCrashRing,
//   仅最近 ~50 行, 专门接住会话中途崩溃), 两者都待 onExit() 里 resumeFromUsb() 重挂 FAT 后一次性追加写入
//   /u_disk_log.txt（FAT 在 U 盘会话期间被卸载、卡被主机独占，不能中途写 FAT，否则破坏
//   文件系统；只能在退出、FAT 重挂后落盘）。
//   ⚠️ 关键修正(相对 2026-11-02 版)：原实现只攒【普通 RAM std::string】，但"电脑一打开 U 盘就
//   自动退出+闪退"这类崩溃发生在会话中途、onExit 根本到不了，普通 RAM 从没被 flush；软重启/看门狗
//   一复位 RAM 全清空，文件里那次崩溃会话一行都不剩(即用户看到的"抓得这么少")。故加一份 RTC_NOINIT 镜像
//   (ESP.restart()/WDT 复位后保留, 掉电才丢)，崩溃会话尾部能撑到下一次成功落盘被捞出来。
//   环形容量受 ESP32-S3 rtc_slow_seg 限制(实测加 4KB 链接溢出 2192B)，故取 1536B 留余量；满则丢最旧、保最新尾部。
//   抓取重点：tud_mounted() 是否在传输中"抖降"、drawState 全刷、低堆闸门(largest)判定、
//   onExit 各收尾步(recordNav/resumeFromUsb/reloadStores)是否走到、最终退出/崩溃原因。
//   落盘路径：SD 卡根目录 /u_disk_log.txt（O_APPEND，跨会话累积）。
// ---------------------------------------------------------------------------
// [2026-11-03 崩溃可捕获化] 双缓冲日志:
//   ① g_usbDiskLog —— 普通 RAM(std::string), 存【本次完整会话】(干净退出时全量落盘, 保留完整时间线);
//   ② g_usbDiskCrashRing —— RTC_NOINIT 环形(跨 ESP.restart()/WDT 复位保留, 掉电才丢), 仅镜像【最近尾部 ~50 行】,
//      专门接住"电脑一打开U盘就自动退出+闪退"这类【会话中途崩溃】(onExit 到不了、RAM 从没 flush、复位即清零)。
//      环形容量受 ESP32-S3 rtc_slow_seg 限制(实测加 4KB 链接溢出 2192B), 故取 1536B 留余量。
// 【开关】USB_DISK_LOG：编译期开关，控制本 U 盘诊断日志(双缓冲: RAM 完整会话 + RTC 环形崩溃兜底)
//   是否参与构建与落盘。
//   - 默认 =1(开)。可在 platformio.ini 的 e39p1 build_flags 加 `-DUSB_DISK_LOG=0` 关闭。
//   - 关闭后 usbDiskLog/usbDiskLogFlush 编译为空操作(不占 RAM/RTC、不写卡)，调用点保留不变。
//   - 用途：量产/长期运行不想写 SD(避免磨损/IO 占用)时关掉；调试 U 盘问题时打开。
#ifndef USB_DISK_LOG
#define USB_DISK_LOG 1
#endif

#if USB_DISK_LOG
static constexpr size_t   kUsbDiskLogCap     = 6000;   // RAM 完整会话上限(字节)
static constexpr size_t   kUsbDiskCrashCap   = 1536;   // RTC 环形容量(字节): 实测 rtc_slow_seg 余量仅 ~1.9KB, 取 1536 留余量
static constexpr uint32_t kUsbDiskCrashMagic = 0x55444247;  // "UDBG": 冷启动 RTC 为随机值, 靠魔数判定缓冲内容可信
static std::string g_usbDiskLog;                         // 本次完整会话(RAM)
RTC_NOINIT_ATTR static char     g_usbDiskCrashRing[kUsbDiskCrashCap];  // RTC 环形本体(线性 memmove 维持可整段 dump)
RTC_NOINIT_ATTR static uint16_t g_usbDiskCrashLen   = 0;   // 环形当前有效长度(满则丢最旧, 仍维持线性)
RTC_NOINIT_ATTR static uint16_t g_crashBaseline     = 0;   // 本次会话开始时环形里"继承自上次(可能崩溃)会话"的字节数(供 flush 把那段标 PRIOR)
RTC_NOINIT_ATTR static uint8_t  g_crashWrapped      = 0;   // 环形曾环绕覆盖过(旧 PRIOR 段不可辨, flush 跳过 PRIOR)
RTC_NOINIT_ATTR static uint32_t g_usbDiskCrashMagic = 0;   // 魔数(冷启动随机, 首次追加且不符时重置)

// 【作用】把一条格式化日志行同时追加进 RAM 完整会话缓冲 与 RTC_NOINIT 环形尾部镜像(软重启/WDT 后仍在)。
//   【入参】fmt — printf 风格格式串；后续为可变参数。
//   【返回值】无。RAM 满则静默丢弃(防 OOM); RTC 满则丢最旧行(保最新尾部=崩溃窗口);
//            冷启动(RTC 随机)首行自动重置缓冲与基准/环绕标志, 防把垃圾当日志。
static void usbDiskLog(const char* fmt, ...) {
  char line[160];
  va_list ap;
  va_start(ap, fmt);
  const int n = vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  if (n <= 0) return;
  char full[200];
  const int fn = snprintf(full, sizeof(full), "[%8lu] %.*s\n",
                          (unsigned long)millis(),
                          std::min((int)sizeof(line) - 1, n), line);
  if (fn <= 0) return;

  // RAM: 本次完整会话(干净退出时全量落盘)
  if (g_usbDiskLog.size() + (size_t)fn <= kUsbDiskLogCap) g_usbDiskLog.append(full, (size_t)fn);

  // RTC: 环形尾部镜像(崩溃存活)
  if (g_usbDiskCrashMagic != kUsbDiskCrashMagic) {  // 冷启动 RTC 随机 -> 首行重置
    g_usbDiskCrashMagic = kUsbDiskCrashMagic;
    g_usbDiskCrashLen = 0; g_crashBaseline = 0; g_crashWrapped = 0;
  }
  if ((size_t)fn > kUsbDiskCrashCap) {  // 单行异常长(正常不会): 只存尾部, 不破坏环形
    memcpy(g_usbDiskCrashRing, full + fn - kUsbDiskCrashCap, kUsbDiskCrashCap);
    g_usbDiskCrashLen = (uint16_t)kUsbDiskCrashCap;
    return;
  }
  if (g_usbDiskCrashLen + (size_t)fn > kUsbDiskCrashCap) {  // 满则丢最旧(线性 memmove 维持可整段 dump)
    const size_t drop = g_usbDiskCrashLen + (size_t)fn - kUsbDiskCrashCap;
    memmove(g_usbDiskCrashRing, g_usbDiskCrashRing + drop, g_usbDiskCrashLen - drop);
    g_usbDiskCrashLen -= (uint16_t)drop;
    g_crashWrapped = 1;  // 已环绕覆盖, 旧 PRIOR 段不可辨, flush 跳过 PRIOR
  }
  memcpy(g_usbDiskCrashRing + g_usbDiskCrashLen, full, (size_t)fn);
  g_usbDiskCrashLen += (uint16_t)fn;
}

// 【作用】把日志落盘到 SD 卡根目录 /u_disk_log.txt(O_APPEND, 跨会话累积)。仅在 FAT 已重挂(resumeFromUsb 后)调用。
//   先倒"上次(可能崩溃)会话"尾部(RTC 环形里本次会话开始前残留、且未环绕的部分, 标 PRIOR),
//   再倒本次完整会话(RAM); 写后清空两者。
//   【入参】无。【返回值】无。写失败或冷启动未初始化则静默(诊断日志非致命)。
static void usbDiskLogFlush() {
  if (g_usbDiskCrashLen == 0 && g_usbDiskLog.empty()) return;
  if (g_usbDiskCrashMagic != kUsbDiskCrashMagic) { g_usbDiskLog.clear(); return; }  // 冷启动未初始化, 不 dump 垃圾
  FsFile f = SdMan.open("/u_disk_log.txt", O_APPEND | O_WRITE | O_CREAT);
  if (f.isOpen()) {
    // 先倒"上次(可能崩溃)会话"残留尾部: 仅当本次会话开始时环形里确有继承内容、且未曾环绕覆盖
    if (g_crashBaseline > 0 && !g_crashWrapped) {
      f.print("==== U-disk PRIOR (survived reset) ====\n");
      f.write((const uint8_t*)g_usbDiskCrashRing, g_crashBaseline);  // 已是带换行的整段, 直接写
      f.print("\n");
    }
    // 再倒本次完整会话
    if (!g_usbDiskLog.empty()) {
      f.print("==== U-disk session ====\n");
      f.print(g_usbDiskLog.c_str());
    }
    f.close();
    g_usbDiskLog.clear();
    g_usbDiskCrashLen = 0; g_crashBaseline = 0; g_crashWrapped = 0;  // 消费后清空
  } else {
    g_usbDiskLog.clear();  // 写失败也清 RAM(避免下次重复); RTC 环形保留到下次重试
  }
}

#else  // !USB_DISK_LOG：usbDiskLog/usbDiskLogFlush 编译为空操作，零开销（不占 RAM/RTC、不写卡）
static inline void usbDiskLog(const char*, ...) {}
static inline void usbDiskLogFlush() {}
#endif

void UsbDiskTransferActivity::onEnter() {
  Activity::onEnter();
  // [2026-11-03] 双缓冲都不在此清空: 若上次 U 盘会话崩溃(从未 flush), 其日志残留在 RTC 环形里,
  //   须留到本次会话末尾 usbDiskLogFlush() 才被倒出并清空; 若上次会议正常 flush, 缓冲早已在 flush 时清空。
  //   记录"本次会话开始时环形里继承自上次(可能崩溃)会话"的字节数, 供 flush 把那段单独标为 PRIOR 倒出;
  //   g_crashWrapped 不在此重置 —— 让它从(可能崩溃的)上次会话原样继承, 若上次曾环绕则本次 flush 跳过 PRIOR(内容已不可辨)。
#if USB_DISK_LOG
  if (g_usbDiskCrashMagic == kUsbDiskCrashMagic) g_crashBaseline = g_usbDiskCrashLen;
  else g_crashBaseline = 0;
#endif
  wasConnected_ = false;        // 复位连接状态，避免上次会话残留误判
  connectedLostSince_ = 0;
  LOG_INF("USB", "U-disk onEnter: start (keep _prevFb, gate-check largest)");
  usbDiskLog("onEnter start");

  // [2026-11-03 静默重启恢复] 先记导航(必须在任何可能的 silentRestart 之前):
  //   ① 低堆闸门触发静默重启时, navPath==kNavUsbDisk 让重启后直接重进 U 盘(而非掉到设置页);
  //   ② 会话中途崩溃(WDT/OOM)重启后也经该记录回 U 盘(USB 线还插着, 比 settings 更贴近原意),
  //     由 main.cpp 的 USB_DISK_RESTART 预算(max 3)防连环崩溃死循环。
  //   index=-1(非列表); onExit 时改写回 kNavSettings 恢复"返回设置页"的导航语义。
  recordNavigation(kNavUsbDisk, -1);

  // [2026-11-03 低堆内存闸门] 取消 baseless/保留 _prevFb 的前提: 进 U 盘时堆要足够健康。
  //   U 盘会话仅需 ≤8KB(4KB USB-SD 弹跳缓冲早在 SD 挂载时已分配 + 退出时 FAT 重挂 ~1-2KB +
  //   reloadSdBackedStores 重读数 KB); 本机保留 _prevFb 时典型 largest ≈ 28KB —— 低于 8KB 说明
  //   堆已被严重碎片化/挤压(长时间使用后), 继续进 U 盘有 OOM 风险, 退出后各界面也要在烂堆里跑。
  //   策略(用户 2026-11-03 定): largest < 8K → 静默重启重进 U 盘(重启后堆全新必然过闸;
  //   连续超 USB_DISK_RESTART_MAX=3 次路由回主页防死循环); ≥8K → 直接打开(保留 _prevFb,
  //   进屏走差分快刷, 无 baseless 全刷黑闪)。注意闸门在 requireSdCard/suspendForUsb 之前执行,
  //   触发重启时 SD 未被卸载、USB 未被接管, 状态干净。
  constexpr size_t kUsbDiskMinLargestBytes = 8 * 1024;  // 8KB: 4KB 弹跳 + FAT 重挂 + store 重读的余量
  const size_t largestNow = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  // 作用: heap_caps_get_largest_free_block(caps) -> 当前堆中最大【连续】空闲块字节数
  //       (决定"一次能分配多大"; 与 free 总量不同, 碎片化时 largest 远小于 free)。
  usbDiskLog("gate: largest=%uB (min %uB)", (unsigned)largestNow, (unsigned)kUsbDiskMinLargestBytes);
  if (largestNow < kUsbDiskMinLargestBytes) {
    LOG_ERR("USB", "U-disk gate: largest=%uB < %uB -> silent restart to re-enter U-disk",
            (unsigned)largestNow, (unsigned)kUsbDiskMinLargestBytes);
    usbDiskLog("gate FAIL -> silentRestart (re-enter U-disk)");
    // 作用: silentRestart() -> 置 RTC 静默重启标志 + blackFlashBeforeRestart() 黑刷清残留 +
    //       ESP.restart(); 重启后 setup() 读 navPath==kNavUsbDisk 直进本 Activity(堆全新)。
    //       连环触发由 main.cpp 的 usbDiskRestartCount 预算(3 次)兜底, 不会无限重启。
    silentRestart();
    return;  // 不可达(ESP.restart 不返回), 仅为语义完整
  }
  LOG_INF("USB", "U-disk onEnter: gate pass (largest=%uB), keep _prevFb -> differential", (unsigned)largestNow);

  // [2026-11-03 决策] 保留 _prevFb（不进 baseless）：上一界面(设置页)进入 U 盘前已分配好
  //   52KB 差分基准(内存中性, 此处不新分配、不释放)；末尾 drawState(0) 因此走差分快刷
  //   (FAST_REFRESH/DU)，消除原先 baseless 全刷的进屏黑闪噪点。退出时也不再重建(见 onExit)，
  //   彻底消除"退出闪退"的脆弱重建点。安全性: displayBuffer() 入口(FreeInkDisplay.cpp:683)
  //   自带 ensurePrevFrameBuffer 兜底 —— 即便 _prevFb 偶发为 null 也会先尝试重分配(此刻堆已过
  //   8KB 闸门必成功)或降级 baseless 全刷，绝不崩。
  //   [历史] 原 2026-11-02 版在此调 display.setBaselessMode(true) 释放 52KB —— 实践证明 U 盘
  //   会话根本用不到那 52KB(仅 4KB 弹跳)，反而制造了"退出重建 52KB 凑不齐 → 闪退"的风险点。

  // SD 守卫：无卡则 requireSdCard() 已画出"请插入 SD 卡"弹窗并延时停留，按既有惯例直接
  //   return（弹窗覆盖在设置页之上，用户看到提示后可按返回退出）；有卡则已挂载成功，继续。
  if (!requireSdCard()) {
    LOG_INF("USB", "U-disk onEnter: SD not ready, abort");
    usbDiskLog("SD not ready, abort");
    return;
  }
  usbDiskLog("SD ready");

#if FREEINK_CAP_USB_MSC
  // 取底层块设备（e39p1 走 SDMMC 的 SdmmcBlockDevice*，其它板走 SPI SdSpiCard*，
  //   二者都 IS-A FsBlockDeviceInterface*）。requireSdCard() 成功后必然非空。
  FsBlockDeviceInterface* dev = SdMan.blockDevice();
  if (dev == nullptr) {
    LOG_ERR("USB", "U-disk: block device unavailable after SD mount");
    usbDiskLog("block device null -> drawState(2)");
    drawState(2);  // 异常兜底：画出"不支持/出错"提示，用户按返回退出
    return;
  }

  // 卸载 FAT 卷、保留块设备：让出卡给 USB 主机，避免并发写破坏文件系统。
  //   作用: SDCardManager::suspendForUsb() -> 仅调 FsVolume::end()（不杀块设备），initialized=false。
  SdMan.suspendForUsb();
  LOG_INF("USB", "U-disk: FAT volume suspended, card handed to USB host");
  usbDiskLog("FAT suspended, card -> USB host");
  // [诊断] LUN 扇区数（USBMSC::begin 的 block_count）：为 0 会直接 begin 失败；
  //   异常小/大值会导致主机 READ CAPACITY 异常 → 不挂载。此 log 在 CDC 重枚举黑窗之前发出, 不会丢。
  LOG_INF("USB", "U-disk: block device sectorCount=%u", (unsigned)dev->sectorCount());
  usbDiskLog("sectorCount=%u", (unsigned)dev->sectorCount());

  // 启动 USB-MSC：把卡作为可移动磁盘枚举给主机。
  //   作用: UsbMassStorage::begin(FsBlockDeviceInterface*) -> 配置 USBMSC 回调 + gMsc.begin(sectors,512) + USB.begin()；
  //         返回 false 表示已在运行或卡为空。内部读 dev->sectorCount() 决定 LBA 数量。
  const unsigned long beginT0 = millis();
  usbDiskLog("before begin: connected=%d mounted=%d", (int)tud_connected(), (int)tud_mounted());
  usbActive_ = usbMs_.begin(dev);
  usbDiskLog("after begin(%lums): connected=%d mounted=%d", (unsigned long)(millis() - beginT0),
             (int)tud_connected(), (int)tud_mounted());
  if (!usbActive_) {
    LOG_ERR("USB", "U-disk: UsbMassStorage::begin failed");
    usbDiskLog("UsbMassStorage::begin failed -> drawState(2)");
    SdMan.resumeFromUsb();  // 恢复卡挂载
    drawState(2);
    return;
  }
  LOG_INF("USB", "U-disk MSC begin ok; re-enumerating for host (state0 -> wait connect)");
  usbDiskLog("MSC begin ok; re-enumerating (state0)");

  // 画出静态说明屏（连接态无关；连接/断开都不再重绘，见 loop()）。
  drawState(0);
#else
  // 本设备未启用 USB-MSC 能力（无原生 USB OTG）：菜单项已被宏隐藏，正常不会进来；
  // 兜底画"不支持"提示，避免引用未编译的成员（usbMs_ / SdMan.blockDevice 等）。
  drawState(2);
#endif
}

void UsbDiskTransferActivity::onExit() {
  LOG_INF("USB", "U-disk onExit: _prevFb kept intact, resuming SD");
  usbDiskLog("onExit start");
  // [2026-11-03 决策] 不再重建 _prevFb：onEnter 没释放它(保留差分基准)，此处直接沿用，
  //   下一界面(设置页)首帧即刻差分快刷、零重建、零退出闪退。删掉了原先脆弱的
  //   setBaselessMode(false)+ensurePrevFrameBuffer() 重建块 —— 那才是"退出闪退"的真风险点
  //   (退出时堆已被 resumeFromUsb/reloadSdBackedStores 搅过, 52KB 连续块未必凑得齐)。

  // [2026-11-03 导航恢复] 会话干净结束, 把导航记录改写回"设置页"(onEnter 时被 kNavUsbDisk
  //   覆盖)。此后若在别处发生静默重启, 不会再被拽回 U 盘。index=-1: 本 Activity 不知道设置
  //   列表选中项, 退出后落设置首项(小 UX 代价; 已知可改进点: 构造参数传回选中索引)。
  recordNavigation(kNavSettings, -1);
  // 作用: usbDiskRestartBudgetReset() -> 清零 main.cpp 的 RTC_NOINIT usbDiskRestartCount
  //       (会话完整走完=堆健康, "连续异常重启"计数归零; 下次再异常从 1 重新数)。
  usbDiskRestartBudgetReset();

  // 收尾：若 loop() 里已经 endUsbSession()（拔线/返回），此处为幂等 no-op；
  // 若是被框架其它路径 pop，则确保卡被重新挂载、store 被补读。
  endUsbSession();
  // [2026-11-03 诊断] endUsbSession() 内的 resumeFromUsb() 已把 FAT 卷重挂，此刻 FAT 可用，
  //   趁机把 RTC 环形缓冲里攒的 U 盘会话日志(含上次崩溃会话尾部)落盘到 /u_disk_log.txt。
  //   落盘失败静默（诊断日志非致命）。
  usbDiskLog("onExit done, flushing");  // 若文件里缺此行, 说明崩在 Activity::onExit() 之前 -> 定位点
  usbDiskLogFlush();
  Activity::onExit();
}

void UsbDiskTransferActivity::loop() {
  // 返回键：主动断开 USB 会话并退回设置页。
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    usbDiskLog("Back key -> manual endUsbSession+finish");
    LOG_INF("USB", "U-disk Back key -> manual finish");
    endUsbSession();
    finish();
    return;
  }

#if FREEINK_CAP_USB_MSC
  // 轮询主机连接状态（仅诊断，不再驱动界面）：
  //   [2026-11-03] 去连接状态提示后，U 盘界面是【连接态无关的静态说明屏】，连接/断开都不再重绘；
  //   本段只维护 wasConnected_ 标记并把 tud_connected/mounted 抖降(瞬时 SCSI 读写造成的误判)记入
  //   RTC 环形缓冲供崩溃诊断，不再调用 drawState()（也就不再产生 spurious baseless 全刷噪点），
  //   也不自动退出会话(MSC 保持运行，用户重插或按 Back 退出)。debounce 观察窗保留：持续断开超窗仍记为
  //   "confirmed"，便于从日志区分"瞬时抖动"与"真拔线"。
  if (usbActive_) {
    // 1s 节流轮询日志：持续记录 tud_connected/mounted，便于从 SD 日志看出是否抖动（抓噪点/误退出根因）。
    static unsigned long s_lastPollLog = 0;
    if (millis() - s_lastPollLog >= 1000) {
      s_lastPollLog = millis();
      usbDiskLog("poll connected=%d mounted=%d", (int)tud_connected(), (int)tud_mounted());
    }

    const bool connected = usbMs_.hostConnected();
    if (connected) {
      if (connectedLostSince_ != 0) {
        // 观察窗内又连上：取消之前的"断开"判定（静默，不重绘），仅记日志便于复盘区分
        // "瞬时 tud_mounted 抖动"与"真拔线"——这是此前日志里完全没记录的一块。
        usbDiskLog("host reconnected within debounce -> cancel disconnect (gapMs=%lu)",
                   (unsigned long)(millis() - connectedLostSince_));
        connectedLostSince_ = 0;
      }
      if (!wasConnected_) {
        wasConnected_ = true;
        // [2026-11-03] 去连接状态提示：连接态不再驱动界面(静态说明屏恒显示)，仅写诊断日志。
        usbDiskLog("host connected (UI static, no redraw)");
        LOG_INF("USB", "U-disk host connected (UI static)");
      }
    } else {
      if (wasConnected_) {
        if (connectedLostSince_ == 0) {
          connectedLostSince_ = millis();
          usbDiskLog("host disconnected (tentative) -> debounce %ums", kDisconnectDebounceMs);
          LOG_INF("USB", "U-disk host disconnected (tentative) -> debounce");
        } else if (millis() - connectedLostSince_ >= kDisconnectDebounceMs) {
          // 确认断开（持续超窗）：仅记诊断日志，不再 drawState 重绘(界面恒为静态说明屏)；
          //   MSC 保持运行，用户可重新插线(→ 静默取消)或按返回键退出。不自动退出会话。
          //   观察窗内(瞬时 tud_mounted 抖动)仍静默不重绘，继续避免 spurious 全刷噪点。
          wasConnected_ = false;
          usbDiskLog("host disconnected confirmed (UI static, no redraw), keep session (replug or Back)");
          LOG_INF("USB", "U-disk host disconnected (confirmed) -> UI static, stay alive");
        }
      }
    }
  }
#endif
}

void UsbDiskTransferActivity::endUsbSession() {
  if (!usbActive_) return;  // 幂等守卫：已收尾则跳过
  LOG_INF("USB", "U-disk endUsbSession: stopping MSC + remounting FAT + reload stores");
  usbDiskLog("endUsbSession: stop MSC + remount FAT + reload stores");
  usbActive_ = false;

#if FREEINK_CAP_USB_MSC
  // 作用: UsbMassStorage::end() -> gMsc.end() 停 MSC + 拆 USB 设备栈；gDev 置空、_active=false。
  usbMs_.end();
  usbDiskLog("MSC stopped");
  // 作用: SDCardManager::resumeFromUsb() -> 在原块设备上重新 begin() FAT 卷，initialized=true。
  //       失败（极端情况）时 initialized 仍为 false，requireSdCard() 后续会兜底重挂。
  SdMan.resumeFromUsb();
  usbDiskLog("FAT remounted");
#endif

  // 作用: Activity::reloadSdBackedStores() -> APP_STATE/RECENT_BOOKS/KOREADER/OPDS 的 loadFromFile()，
  //       把 USB 会话期间主机可能增删的文件（如新传的书）反映进内存单例。
  reloadSdBackedStores();
  usbDiskLog("stores reloaded");  // [2026-11-03] 若崩在 reload 内, 文件里会停在 "FAT remounted" 之后无此行 -> 定位点
}

// ---------------------------------------------------------------------------
// U 盘模式界面布局（e39p1 实机 552x768 Portrait 逻辑坐标；底栏用屏高相对定位，跨屏型不裁切）
//   [2026-11-03 去连接状态提示] 原"状态胶囊(state0 描边/state1 实心黑)+副文案"随主机插拔跳变、
//     每次 baseless 全刷都是噪点来源，且"已连接/等待"对用户无实质操作价值 → 整段删除。
//     现改为【连接态无关的静态说明屏】：顶栏 → U 盘图标 → 居中静态提示语(STR_USB_DISK_WAIT_SUB,
//     连接态无关) → 3 条编号说明(连接电脑 / 安全弹出 / 返回退出)。drawState(0)/(1) 渲染完全一致，仅 state==2
//     为"不支持"兜底；loop() 不再因 usbMs_.hostConnected() 跳变调用 drawState 重绘，连接态只写诊断日志。
//   顶栏：大标题(左) + "USB Disk" 小标(右) + 分隔线
//   中部：U 盘图形图标 → 居中静态提示语 → 3 条编号说明
//   底栏：分隔线 + "返回键：退出并重新挂载 SD 卡"
// 【2026-11-02 布局修正】初版按 480x800 标定, 实机 552x768 且 CJK 行高≈42px：
//   图标→提示语间隙过大、底栏 744+42=786 超出 768 被裁。全部压缩重排。
// ---------------------------------------------------------------------------
namespace {

// 字体：正文/标题统一用宿主字体 UI_12（拉丁 12pt）；含 CJK 字符时 GfxRenderer::fallbackFontMap_
//   会自动回退到 flash 14pt 中文字体(NOTOSANSSC_UI_14, 见 main.cpp:880)——与 PhoneTransferActivity
//   的内容字号完全一致（手机传输正文也是 UI_12 + CJK 回退 14pt）。右上角 "USB Disk" 是语言无关的
//   设计元素，固定英文用 UI_12。行高用 uiLineHeight() 取"真实绘制行高"(CJK 走 14pt 行高≈42px)，
//   避免按 UI_12 矮行高排版中文导致上下拥挤重叠。
constexpr int kUiFont = UI_12_FONT_ID;
constexpr int kTagFont = UI_12_FONT_ID;

// 【作用】取 UI 正文的"真实绘制行高"：宿主字体 UI_12 行高偏矮(12pt≈18px)，但 CJK 字经
//   GfxRenderer::fallbackFontMap_ 自动回退到 14pt 中文字体(行高≈42px)；若直接按 UI_12 行高排版
//   中文会上下拥挤重叠。故 CJK 语言下返回 14pt 行高、其它语言返回宿主字体行高，与
//   PhoneTransferActivity::renderWithWifi() 的 effectiveLineH 语义一致。
//   【入参】renderer — 全局 GfxRenderer 引用；fontId — 宿主字体 ID（本界面恒为 UI_12_FONT_ID）。
//   【返回值】int — 该语言下真实绘制行高（px）。
static int uiLineHeight(GfxRenderer& renderer, const int fontId) {
  const Language lang = I18n::getInstance().getLanguage();
  if (lang == Language::ZH) return renderer.getLineHeight(NOTOSANSSC_UI_14_FONT_ID);
  return renderer.getLineHeight(fontId);
}

// 垂直节奏常量（y 均为"顶边"坐标；GfxRenderer::drawText/drawCenteredText 内部 +ascender；
// CJK 14pt 行高 ≈42px, 行与行的间隙按此留足）
constexpr int kMarginX = 28;        // 左右统一边距
constexpr int kTitleY = 30;         // 顶栏标题顶边 y（30+42=72, 与 76 分隔线相接）
constexpr int kHeaderLineY = 76;    // 顶栏分隔线 y
constexpr int kIconTopY = 118;      // 图标机身顶边 y（图标区 118~232）
constexpr int kIntroY = 268;        // 居中静态提示语顶边 y（图标底 232 + 36 间隙；连接态无关, 不再随插拔跳变）
constexpr int kListY = 410;         // 编号说明首行顶边 y（提示语 268+42=310 底 + 100 间隙, 留足不压列表）
constexpr int kListLineGap = 14;    // 说明行行距（在 lineH≈42 基础上加 → rowH≈56）
constexpr int kFooterFromBottom = 64;  // 底部分隔线距屏底（屏高相对, 防 768 高度屏裁字）
constexpr int kFooterTextGap = 14;     // 分隔线与提示文字顶边间距

// 【作用】画顶栏：左侧大标题（tr(STR_USB_DISK_MODE_TITLE)）、右上角固定英文小标
//         "USB Disk"（语言无关的品牌式标签，两个语言下都不变）、下方贯穿分隔线。
//   【入参】renderer — 全局 GfxRenderer 引用（成员 renderer 的别名，仅为让 file-static
//           helper 复用同一套常量）。
//   【返回值】无。
void drawHeader(GfxRenderer& renderer) {
  // 作用: drawText(fontId,x,y,text,black,style) — y 为文字顶边(内部加 ascender)，x 为左边缘。
  renderer.drawText(kUiFont, kMarginX, kTitleY, tr(STR_USB_DISK_MODE_TITLE), true, EpdFontFamily::REGULAR);
  // 右上角小标：右对齐 = 屏宽 - 边距 - 文本宽。
  const char* tag = "USB Disk";
  const int tagW = renderer.getTextWidth(kTagFont, tag);
  renderer.drawText(kTagFont, renderer.getScreenWidth() - kMarginX - tagW, kTitleY + 8, tag, true,
                    EpdFontFamily::REGULAR);
  // 作用: drawLine(x1,y1,x2,y2,lineWidth,state) — 画指定线宽的直线（state=true 画黑）。
  renderer.drawLine(kMarginX - 4, kHeaderLineY, renderer.getScreenWidth() - kMarginX + 4, kHeaderLineY, 1, true);
}

// 【作用】画居中的 U 盘（闪存盘）图标：圆角机身 + 挂绳孔 + 帽缝 + 金属插头(两道接触缺口)。
//         全部用 fillRoundedRect/fillRect 实心黑 + 白色镂空(Color::White=清位)绘制，
//         告别旧版"细线丑图"，e-ink 黑白对比清晰、无位图资源依赖。
//   【入参】renderer — 同上。
//   【返回值】无。
void drawUsbIcon(GfxRenderer& renderer) {
  const int cx = renderer.getScreenWidth() / 2;  // 水平中轴
  const int top = kIconTopY;                     // 图标区顶边（常量集中管理, 118）

  // 机身（圆角实心黑块）：宽 76、高 82，圆角 16。
  renderer.fillRoundedRect(cx - 38, top, 76, 82, 16, Color::Black);
  // 挂绳孔（白色圆，位于机身顶部居中）。
  renderer.fillRoundedRect(cx - 7, top + 12, 14, 14, 7, Color::White);
  // 帽缝（白色横条，区分插帽与机身主体）。
  renderer.fillRect(cx - 38, top + 44, 76, 6, false);
  // 金属插头（接在机身正下方，实心黑，宽 40 高 30 圆角 6）。
  renderer.fillRoundedRect(cx - 20, top + 84, 40, 30, 6, Color::Black);
  // 插头两道接触缺口（白色横条，模拟 USB 金属触点）。
  renderer.fillRect(cx - 20, top + 92, 40, 4, false);
  renderer.fillRect(cx - 20, top + 102, 40, 4, false);
}

// [2026-11-03] drawStatusPill() 已删除：连接状态胶囊(state0 描边"等待连接"/state1 实心黑"●已连接")
//   随主机插拔跳变、每次 baseless 全刷都是噪点来源，且对用户无实质操作价值 → 整段移除；连接态提示
//   由连接无关的静态说明屏取代（见 drawState）。其依赖的常量(kPillY/kPillH/kPillRadius/kPillPadX/
//   kDotSize/kDotGap/kSubGap)一并删除。

// 【作用】居中 + 自动换行绘制：先 wrappedText() 按屏宽把 text 断成多行（UTF-8/CJK/英文安全），
//   再逐行 drawCenteredText() 居中。专治英文长句在 14pt 下超出 552px 屏宽、而 drawCenteredText
//   不换行导致左右溢出的问题（副文案/底栏此前用裸 drawCenteredText，英文必溢出）。
//   【入参】renderer — 同上；fontId — 字体；firstY — 首行顶边 y；text — 文案；black/style — 同 drawCenteredText。
//   【返回值】int — 最后一行之后的下一个 y（便于上层继续向下排版）。
static int drawCenteredWrapped(GfxRenderer& renderer, const int fontId, int firstY, const char* text,
                              const bool black, const EpdFontFamily::Style style) {
  const int maxW = renderer.getScreenWidth() - kMarginX * 2;  // 左右各留 kMarginX 对称边距
  const int lineH = uiLineHeight(renderer, fontId);
  // wrappedText(fontId,text,maxWidth,maxLines,style)：至多 maxLines 行，溢出 UTF-8 安全截断加省略号。
  const auto lines = renderer.wrappedText(fontId, text, maxW, 3, style);
  int y = firstY;
  for (const auto& ln : lines) {
    renderer.drawCenteredText(fontId, y, ln.c_str(), black, style);
    y += lineH;
  }
  return y;
}

}  // namespace

void UsbDiskTransferActivity::drawState(const int state) {
  // [2026-11-02 诊断] 每次 drawState 都会触发一次 baseless FULL_REFRESH（e-ink 全刷本身即灰阶噪点/
  //   黑闪）。记录每次调用的时间点，配合 SD 日志即可定位"噪点/变黑"是否由 spurious 重绘引起。
  //   [2026-11-03] 去连接状态提示后：state0/state1 渲染完全一致(静态说明屏)，仅在 onEnter 画一次；
  //   loop() 不再因连接态跳变调本函数，故全刷次数锐减，噪点源被掐掉。state==2 为"不支持"兜底。
  usbDiskLog("drawState(%d)", state);
  // 清屏后按设计稿重画整屏。各 y 为顶边坐标（drawText/drawCenteredText 内部加 ascender，
  // 修正旧实现"y 为基线"的错误注释——实际实现 GfxRenderer.cpp:758 yPos = y + ascender）。
  renderer.clearScreen();
  drawHeader(renderer);

  // 底栏：屏高相对定位（768 高 → 分隔线 704、文字 718~760, 不再超出裁字）。
  const int footerLineY = renderer.getScreenHeight() - kFooterFromBottom;
  const int footerTextY = footerLineY + kFooterTextGap;

  // state 2（本设备不支持/异常兜底，正常不出现）：顶栏 + 居中提示 + 返回提示，复用旧 key。
  if (state == 2) {
    const int midY = (renderer.getScreenHeight() - uiLineHeight(renderer, kUiFont)) / 2;
    renderer.drawCenteredText(kUiFont, midY, tr(STR_USB_DISK_UNSUPPORTED), true, EpdFontFamily::REGULAR);
    renderer.drawCenteredText(kUiFont, footerTextY, tr(STR_PRESS_BACK_EXIT), true, EpdFontFamily::REGULAR);
    renderer.displayBuffer();
    return;
  }

  // [2026-11-03] 连接态无关的静态说明屏：state0/state1 渲染完全一致(不再有等待/已连接的视觉差异)。
  //   图标下方放一条居中静态提示语(STR_USB_DISK_WAIT_SUB, 连接/未连接都成立)，再列 4 条编号说明：
  //   ① 连接电脑本机为 U 盘(STR_USB_DISK_STEP_CONNECT) ② 安全弹出(STR_USB_DISK_STEP_EJECT)
  //   ③ 返回退出自动重挂(STR_USB_DISK_STEP_EXIT) ④ 连不上?重新插拔(STR_USB_DISK_STEP_REPLUG)。
  //   [2026-11-03 末] 第 4 条 REPLUG 改为**常驻**：无论 USB 是否已连接都固定显示(界面本就连接态无关)，
  //   不再仅在"未连接"时单独出现——与用户要求"第四点要常驻在提示词里面"一致。
  drawUsbIcon(renderer);
  // 居中静态提示语（紧贴图标下方；超宽自动换行，绝不左右溢出 552px 屏宽）
  drawCenteredWrapped(renderer, kUiFont, kIntroY, tr(STR_USB_DISK_WAIT_SUB), true, EpdFontFamily::REGULAR);

  // 编号说明列表（序号已含在 i18n 文案里，左对齐带缩进）。
  //   CJK 14pt 每字宽≈34px, 中文整句常超一行 → 逐条 wrappedText() 自动断行(UTF-8/CJK 安全,
  //   超 maxLines 用省略号截断), 行高按真实绘制行高(uiLineHeight)推进, 避免中文按 UI_12 矮行高拥挤。
  const int lineH = uiLineHeight(renderer, kUiFont);  // CJK 14pt ≈42px / 拉丁 12pt ≈18px
  const int listX = kMarginX + 16;
  const int listMaxW = renderer.getScreenWidth() - listX - kMarginX;  // 右侧留对称边距
  // [2026-11-03 末] steps 固定 4 条、全部常驻(连接态无关)：REPLUG 不再按"未连接"条件单独出现。
  const char* steps[4] = {
      tr(STR_USB_DISK_STEP_CONNECT),
      tr(STR_USB_DISK_STEP_EJECT),
      tr(STR_USB_DISK_STEP_EXIT),
      tr(STR_USB_DISK_STEP_REPLUG),
  };
  int stepY = kListY;  // 当前行顶边 y, 逐行推进
  for (int i = 0; i < 4; ++i) {
    // 作用: wrappedText(fontId,text,maxWidth,maxLines,style) -> 按宽断行(词级+CJK 逐字),
    //       返回至多 maxLines 行, 溢出 UTF-8 安全截断加省略号。
    const auto lines = renderer.wrappedText(kUiFont, steps[i], listMaxW, 2, EpdFontFamily::REGULAR);
    for (const auto& ln : lines) {
      renderer.drawText(kUiFont, listX, stepY, ln.c_str(), true, EpdFontFamily::REGULAR);
      stepY += lineH;
    }
    stepY += kListLineGap;  // 条与条之间的额外间隙
  }

  // 底栏：分隔线 + 返回键提示（超宽自动换行，绝不左右溢出）
  renderer.drawLine(kMarginX - 4, footerLineY, renderer.getScreenWidth() - kMarginX + 4, footerLineY, 1, true);
  drawCenteredWrapped(renderer, kUiFont, footerTextY, tr(STR_USB_DISK_FOOTER), true, EpdFontFamily::REGULAR);

  // 作用: GfxRenderer::displayBuffer() -> 把离屏缓冲推到墨水屏（默认 FAST_REFRESH）。
  renderer.displayBuffer();
}
