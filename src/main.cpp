// =====================================================================
//  main.cpp
//  【文件作用】
//    CrossPoint Reader 固件入口（Arduino-ESP32 框架）。负责上电一次性
//    初始化 setup()、永久性主循环 loop()，以及深度睡眠/唤醒、静默重启
//    (heap 碎片整理)、字体注册与首屏路由。
//  【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//  ---------------------------------------------------------------------
//  系统/框架层
//    <Arduino.h>            → Arduino 入口 setup()/loop()、Serial、delay()、millis()、yield()
//    <SPI.h>                → SPI 总线对象 SPI、SPIClass::begin()
//    <cstring>              → C 字符串函数：strlen()/memcpy()/strcmp()
//    <cstdio>               → snprintf()：把文件字节数格式化为 "xx.x KB" 字符串(CMD:SD 树形输出用)
//    <freertos/task.h>      → uxTaskGetStackHighWaterMark(nullptr)：内存日志里打印 loopTask 栈高水位(评估能否缩栈)
//  板型/硬件抽象(HAL)
//    <BoardConfig.h>        → BoardConfig 命名空间：ACTIVE 当前板型、holdPowerRails()、deviceIsX3()
//    <HalDisplay.h>         → 全局 display(HalDisplay)：begin()/deepSleep()/getBufferSize()/getFrameBuffer()
//    <HalGPIO.h>            → 全局
//    gpio(HalGPIO)：begin()/update()/isPressed()/getWakeupReason()/verifyPowerButtonWakeup() <HalPowerManager.h>    →
//    全局 powerManager(HalPowerManager)：begin()/setPowerSaving()/startDeepSleep()/Lock <HalStorage.h>         → 全局
//    Storage(HalStorage)：begin()/ready()/openFileForWrite()/loadFromFile() <HalSystem.h>          →
//    HalSystem：begin()/checkPanic()/isRebootFromPanic() <HalClock.h>           → 全局 halClock(HalClock)：begin()
//    <HalTiltSensor.h>      → 全局 halTiltSensor(HalTiltSensor)：begin()/update()/deepSleep()/hadActivity()
//  显示/字体
//    <GfxRenderer.h>        →
//    GfxRenderer(renderer)：begin()/insertFont()/getFrameBuffer()/displayBuffer()/getScreenHeight()
//    <FontCacheManager.h>   → FontCacheManager 类：setFontDecompressor()
//    <FontDecompressor.h>   → FontDecompressor 类：init()
//    <builtinFonts/all.h>   → 内置字体位图：notoserif_*/notosans_*/ubuntu_*(UI 12pt；10pt/8pt 烘焙字体已移除)
//    <Epub.h>               → EPUB 解析类型（供阅读器活动使用）
//  活动/UI/输入
//    <activities/Activity.h>            → Activity 基类：loop()/onEnter()/onExit()
//    <activities/ActivityManager.h>     → 全局
//    activityManager：loop()/goHome()/goToReader()/goToSleep()/replaceActivity()
//    <activities/settings/SdFirmwareUpdateActivity.h> → SdFirmwareUpdateActivity 类（恢复刷机界面）
//    <MappedInputManager.h>  → 全局 mappedInputManager：isPressed()/wasReleased()
//    <UITheme.h>             → UITheme::getInstance().reload()
//    <ButtonNavigator.h>     → ButtonNavigator::setMappedInputManager()
//    <ScreenshotUtil.h>      → ScreenshotUtil::takeScreenshot()
//    "touch/E39P1Touch.h"    → e39p1_touch 桥接层: e39p1TouchInit()/e39p1TouchPoll()(仅 ENABLE_E39P1_TOUCH 下声明)
//  存储/网络/状态
//    <I18n.h>                → I18N 对象：setLanguage()/tr()、Language 枚举
//    <Logging.h>             → 日志宏 LOG_INF/LOG_ERR/LOG_DBG、logSerial
//    <CrossPointSettings.h>  → CrossPointSettings/SETTINGS：loadFromFile()/getSleepTimeoutMs()/sleepScreen
//    <CrossPointState.h>     → CrossPointState/APP_STATE：openEpubPath/lastSleepFromReader/showBootScreen/saveToFile()
//    <KOReaderCredentialStore.h> → KOREADER_STORE：loadFromFile()
//    <OpdsServerStore.h>     → OPDS_STORE：loadFromFile()
//    <RecentBooksStore.h>    → RECENT_BOOKS：loadFromFile()
//    <SdCardFontSystem.h>    → 全局 sdFontSystem：begin()(discover + 按名加载 SD 字族 +
//                              setupUiFallbacks 注册 UI CJK fallback)、fontsDiscovered()、
//                              ensureLoaded()、markRegistryDirty()
//    <fontIds.h>             → 字体 ID 常量 NOTOSERIF_14_FONT_ID 等
//    <images/LoadingIcon.h>  → LoadingIcon 位图、LOADINGICON_WIDTH/HEIGHT
//  【约定】固件无命令行输入，下文以"调用效果 + 典型返回值"描述运行时行为。
// =====================================================================

// ---------- 头文件（清单见上方） ----------
#include <Arduino.h>
#include <BoardConfig.h>
#include <driver/gpio.h>  // gpio_set_direction()/gpio_num_t/GPIO_INTR_LOW_LEVEL/gpio_pullup_dis()/gpio_pulldown_dis()/gpio_hold_dis(): 屏断电后把 EPD SPI 脚设为高阻, 切断反向灌流漏电

#include <cstdio>  // snprintf: 格式化文件大小(KB)字符串(CMD:SD 树形输出用)

// Wire.h 提供: TwoWire 类 + 全局实例 Wire/Wire1; 方法 begin(sda,scl,hz) / beginTransmission(addr)
//              / write(byte) / endTransmission(sendStop) / requestFrom(addr,len,stop) / read() / end()。
//              仅 CMD:I2C 总线扫描使用(枚举从机地址 + 读 WHO_AM_I 识别芯片型号)。
#include <Epub.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalShakeSensor.h>  // 晃动翻页: e39p1 MXC6655XA 加速度计(Wire.begin/end 控制上/下电)
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltSensor.h>
#include <I18n.h>
#include <Logging.h>
#include <SPI.h>
#include <WiFi.h>  // WiFi 头([2026-11-23 CMD 精简后 main.cpp 已无直接调用], 保留兜底 WebServer 等传递依赖)
#include <Wire.h>
#include <builtinFonts/all.h>
#include <freertos/task.h>  // uxTaskGetStackHighWaterMark(nullptr): 内存日志打印 loopTask 栈高水位(评估能否缩栈)

#include "network/TaskWorker.h"     // TaskWorker::instance().begin()：开机建常驻后台线程, 承接所有 pthread 网络任务
#include "network/WifiReconnect.h"  // wifiKeepAliveTick()：主循环每轮检查 Wi-Fi 延迟关闭计时(见 keep-alive 说明)
#include "util/TaskWatchdog.h"  // resetTaskWatchdogIfSubscribed()：装到 EpdBus 长 BUSY 等待钩子, 防 displayBuffer 阻塞触发 TWDT
#ifdef ENABLE_E39P1_TOUCH
#include "touch/E39P1Touch.h"  // e39p1_touch 分支: Hynitron CST826 触摸桥接层(仅 touch build 编入/链接; 其它 env 不引用)
#endif
#ifdef CROSSPOINT_CJK_FLASH_FONT
// [2026-09-10] Flash-resident CJK UI 字体 (tools/bake_ui_cjk.py 生成): 见上 setupDisplayAndFonts()。
//   不进 all.h —— 这些文件可能不存在 (用户未跑 bake_ui_cjk.py), 走独立条件包含。
// [2026-10-26] 日文字库已移除: notosansjp_ui_14_{bold,regular}.h 两个烘焙头文件
//   (合计 ~343.6KB flash rodata)不再包含, Language::JP 亦已从 I18n 枚举删除。
//   若要恢复日文: 从 /tmp/crosspoint-japanese.yaml.bak 找回 japanese.yaml →
//   重跑 scripts/gen_i18n.py + tools/bake_ui_cjk.py → 还原下列被删代码。
// [2026-12-02] e39p1_jan(日本版)恢复日文: japanese.yaml 已回到 translations/, 恢复走
//   编译宏 CROSSPOINT_ENABLE_JA 门控, 且【双 SC 产物】把影响圈死在 jan env 内
//   (2026-12-02 用户拍板"jan 只是测试用, 尽量不影响所有环境"):
//   · 非 jan env: include 纯中文版 SC(notosanssc_ui_14_{bold,regular}.h, 3695 字,
//     字形与 2026-11-30 生产版完全一致) —— bin 不背任何日文字形(+77KB 假名已剔除);
//   · jan env: include 含假名并集版 SC(notosanssc_ui_14_ja_*.h, 3894 字; 符号名与
//     纯中文版相同, 两份 .h 永不同时编入) + JP 字体(notosansjp_ui_14_*.h, 914 字)。
//   两套 SC 的字体 ID 分别是 NOTOSANSSC_UI_14_FONT_ID / NOTOSANSSC_UI_14_JA_FONT_ID
//   (见 src/fontIds.h), 由下方注册段按宏分流。
#if defined(CROSSPOINT_ENABLE_JA)
#include <builtinFonts/notosanssc_ui_14_ja_bold.h>
#include <builtinFonts/notosanssc_ui_14_ja_regular.h>
#include <builtinFonts/notosansjp_ui_14_bold.h>
#include <builtinFonts/notosansjp_ui_14_regular.h>
#else
#include <builtinFonts/notosanssc_ui_14_bold.h>
#include <builtinFonts/notosanssc_ui_14_regular.h>
#endif  // CROSSPOINT_ENABLE_JA
#endif
#include <driver/gpio.h>      // 作用: gpio_install_isr_service —— 在 setup 最早期预装 GPIO 中断服务(见 setup 内注释)
#include <esp32-hal-psram.h>  // 作用: psramFound() —— 运行时判定是否挂载 PSRAM(无 PSRAM 工程恒返回 false)
#include <esp_heap_caps.h>    // 作用: heap_caps_get_free_size/largest_free_block —— loop() 内存水位日志(5s 周期)
#include <esp_ota_ops.h>  // 作用: esp_ota_mark_app_valid_cancel_rollback() —— OTA 回滚确认(把当前槽翻 VALID, 防 bootloader 回滚旧槽)
#include <esp_sleep.h>  // 作用: esp_sleep_enable_ext1_wakeup()/esp_deep_sleep_start() —— 深睡 EXT1 唤醒配置与入睡接口(测试入口见 enterDeepSleep)

#include <atomic>  // std::atomic: 跨 loopTask/render 任务共享的屏供电状态与空闲计时(见 PWR-SAVE 段)
#include <cstring>
#include "SilentRestart.h"  // [2026-09-20] 导航记录: kNav* 路径常量 + recordNavigation() 声明
#include <vector>  // std::vector: 目录树/文件列表遍历容器(runPullCloud 的 PullFileEntry 收集)

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "KOReaderCredentialStore.h"
#include "MappedInputManager.h"
#include "NvsStore.h"  // 开机密码/关机画面按用户要求存于 NVS
#include "OpdsServerStore.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "WifiCredentialStore.h"
#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "activities/home/HomeActivity.h"  // [2026-10-16] 非 Silent 启动时 setup() 调 HomeActivity::resetPersistedSelection() 清首页选中记忆, 开机默认选中 Book
#include "activities/network/CrossPointWebServerActivity.h"  // [传书低堆重启 type=4] 重启后直达的电脑传书(自动连网 + Web 服务)
#include "activities/network/WifiSelectionActivity.h"  // CMD:WIFI 预设账号密码直接连接 WifiSelectionActivity
#include "activities/reader/ReaderUtils.h"  // [2026-10-12 全局方向] setup 后应用 SETTINGS.orientation 到全部 UI
#include "activities/settings/SdFirmwareUpdateActivity.h"
#include "activities/syncapp/OtherTransferActivity.h"  // [传书低堆重启 type=5] 重启后直达的传书指南页(Confirm 回热点流程)
#include "activities/syncapp/PhoneTransferActivity.h"  // WEB 低堆静默重启后直达的传书页(QR + Web 服务)
#include "activities/usbdisk/UsbDiskTransferActivity.h"  // [2026-11-03 U 盘低堆闸门] 静默重启后直达的 U 盘传书(navPath==kNavUsbDisk 路由)
#include "activities/vrcode/VRCodeActivity.h"  // [2026-11-10 扫码入口静默重启] reopenType 14/15 直达的扫码绑定/重新配网页(QR + BLE)
#include "activities/syncapp/SystemUpdateActivity.h"  // [2026-11-10 更新入口静默重启] reopenType 16 直达的系统更新页
#include "activities/settings/FontUpdateActivity.h"   // [2026-11-10 更新入口静默重启] reopenType 17 直达的字体更新页
#include "activities/phonepush/PhonePushActivity.h"   // [2026-11-11 云端入口静默重启] reopenType 19 直达的云端列表页
#if defined(LOG_WRITE_SDCARD) && LOG_WRITE_SDCARD
#endif
#include "components/OptionPopup.h"               // OptionPopup: 覆盖层弹窗(确认/取消), 非独立 Activity
#include "components/UITheme.h"
#include "components/themes/lyra/LyraTheme.h"  // LyraMetrics::values.headerHeight: 下载完成提示复用 GUI.drawHeader,标题栏与其同高
#include "fontIds.h"
#include "images/LoadingIcon.h"
#include "util/ButtonNavigator.h"
#include "util/DeviceUtils.h"
#include "util/ScreenshotUtil.h"
const char* const TAG = "Main";
// =====================================================================
//  全局对象（程序生命周期内一直存在，被 setup/loop 共享）
//  注意：这些不是类成员，而是文件级全局变量；它们跨函数共享状态。
// =====================================================================
// 图形渲染器，绑定显示硬件 display
//   调用 display 的构造（全局 HAL 对象，BoardConfig 提供）
GfxRenderer renderer(display);
// 输入管理器：把物理 GPIO 按键映射为语义按键，绑定 gpio + renderer
MappedInputManager mappedInputManager(gpio, renderer);
// 活动栈管理器：负责 push/replace 各个界面 Activity
ActivityManager activityManager(renderer, mappedInputManager);
// 字体解压器（读者字体是压缩存储的，渲染前需解压）
FontDecompressor fontDecompressor;
// SD 卡字体系统：扫描/加载 SD 上的自定义字体
SdCardFontSystem sdFontSystem;
// 字体缓存管理器：调用 renderer.getFontMap() 拿字体表、getSdCardFonts() 拿 SD 字体集合
FontCacheManager fontCacheManager(renderer.getFontMap(), renderer.getSdCardFonts());

// 最早允许进入睡眠的时间戳(ms)。setup 末尾设为 millis()+2000，
// 确保开机后 2 秒内不会因为"按住电源键"误触睡眠。
static unsigned long allowSleepAt = 0;
static void handleSerialCmd(const String& cmd);  // CMD 指令统一处理函数(由 loop 分发,定义见下方)
static void onPanelPush();                       // [PWR-SAVE] 推屏钩子(定义在 loop 上方): 每次推屏续期空闲计时
static void onPreRender();                       // [PWR-SAVE] 预渲染钩子(定义在 loop 上方): 绘制前先上电
// [2026-10-26] 低电量弹窗 latch 标志(见 loop() 电池轮询段 + setupDisplayAndFonts 的 overlay 钩子)。
static bool g_lowBatteryWarned = false;        // 本放电周期是否已弹过(防重复弹)
static bool g_lowBatteryPopupVisible = false;  // overlay 钩子是否绘制低电量弹窗
static bool g_lowBatteryTestHold = false;      // 低电量弹窗测试保持(原 CMD:LOWBAT 入口已删): 置位期间挂起"充电复位", 弹窗稳定驻留供目视
// [2026-11-16] 低电量提醒电压阈值改回 3.5V = 3500mV(用户要求"<=3.5 才提示"; 历史: 原 3.5V
//   → 2026-10-30 改 3.7V → 本次改回)。电池电压 <= 此值且【不充电】时弹提醒(判定用 <=, 3500mV
//   整点也弹); [2026-11-19] 复位改为"只要在充电即撤弹窗", 不再要求电压回升到 >= 此值(插上
//   充电瞬间 mv 仍低也立即撤)。判定走电压而非百分比, 标定表改动不会让阈值错位。全 env 通用。
static constexpr uint16_t kLowBatteryThresholdMv = 3500;
// [2026-11-28 回退] 2026-11-20 方案3(低电 PLL 放慢, kEpdSlowPllEnterMv/ExitMv + g_epdSlowPll
//   滞回门控 + setSlowPll 透传链)已整体撤回: 用户实测黑影反而更容易出现, 怀疑 warm 快速唤醒
//   分支每帧新增的 0x30 寄存器写入扰动敏感窗口时序所致。撤回后电池轮询恢复原状, PLL 恒 0x0F
//   厂商原值。详见 Uc8279Driver.cpp 同日注释。
void runPullCloud(
    const String& root);  // CMD:PULL [root] —— 把 sdcard 上 root(默认 /cloud)递归打包成二进制流, 供 PC 端脚本保存到桌面
// =====================================================================
//  字体注册：把内置字体(bitmap/compressed)包装成 EpdFont / EpdFontFamily，
//  稍后在 setupDisplayAndFonts() 里 insertFont() 注册进渲染器。
//  模拟：每个 EpdFont(pointer) 持有一份字形位图；Family 把 常规/粗体/斜体/粗斜 组合起来。
// =====================================================================
EpdFont notoserif14RegularFont(&notoserif_14_regular);
EpdFont notoserif14BoldFont(&notoserif_14_bold);
EpdFont notoserif14ItalicFont(&notoserif_14_italic);
EpdFont notoserif14BoldItalicFont(&notoserif_14_bolditalic);
EpdFontFamily notoserif14FontFamily(&notoserif14RegularFont, &notoserif14BoldFont, &notoserif14ItalicFont,
                                    &notoserif14BoldItalicFont);
#ifndef OMIT_FONTS  // 关闭 OMIT_FONTS 时一并注册 12/16/18 号 NotoSerif 与 12/14/16/18 号 NotoSans
EpdFont notoserif12RegularFont(&notoserif_12_regular);
EpdFont notoserif12BoldFont(&notoserif_12_bold);
EpdFont notoserif12ItalicFont(&notoserif_12_italic);
EpdFont notoserif12BoldItalicFont(&notoserif_12_bolditalic);
EpdFontFamily notoserif12FontFamily(&notoserif12RegularFont, &notoserif12BoldFont, &notoserif12ItalicFont,
                                    &notoserif12BoldItalicFont);
EpdFont notoserif16RegularFont(&notoserif_16_regular);
EpdFont notoserif16BoldFont(&notoserif_16_bold);
EpdFont notoserif16ItalicFont(&notoserif_16_italic);
EpdFont notoserif16BoldItalicFont(&notoserif_16_bolditalic);
EpdFontFamily notoserif16FontFamily(&notoserif16RegularFont, &notoserif16BoldFont, &notoserif16ItalicFont,
                                    &notoserif16BoldItalicFont);
EpdFont notoserif18RegularFont(&notoserif_18_regular);
EpdFont notoserif18BoldFont(&notoserif_18_bold);
EpdFont notoserif18ItalicFont(&notoserif_18_italic);
EpdFont notoserif18BoldItalicFont(&notoserif_18_bolditalic);
EpdFontFamily notoserif18FontFamily(&notoserif18RegularFont, &notoserif18BoldFont, &notoserif18ItalicFont,
                                    &notoserif18BoldItalicFont);

EpdFont notosans12RegularFont(&notosans_12_regular);
EpdFont notosans12BoldFont(&notosans_12_bold);
EpdFont notosans12ItalicFont(&notosans_12_italic);
EpdFont notosans12BoldItalicFont(&notosans_12_bolditalic);
EpdFontFamily notosans12FontFamily(&notosans12RegularFont, &notosans12BoldFont, &notosans12ItalicFont,
                                   &notosans12BoldItalicFont);
EpdFont notosans14RegularFont(&notosans_14_regular);
EpdFont notosans14BoldFont(&notosans_14_bold);
EpdFont notosans14ItalicFont(&notosans_14_italic);
EpdFont notosans14BoldItalicFont(&notosans_14_bolditalic);
EpdFontFamily notosans14FontFamily(&notosans14RegularFont, &notosans14BoldFont, &notosans14ItalicFont,
                                   &notosans14BoldItalicFont);
EpdFont notosans16RegularFont(&notosans_16_regular);
EpdFont notosans16BoldFont(&notosans_16_bold);
EpdFont notosans16ItalicFont(&notosans_16_italic);
EpdFont notosans16BoldItalicFont(&notosans_16_bolditalic);
EpdFontFamily notosans16FontFamily(&notosans16RegularFont, &notosans16BoldFont, &notosans16ItalicFont,
                                   &notosans16BoldItalicFont);
EpdFont notosans18RegularFont(&notosans_18_regular);
EpdFont notosans18BoldFont(&notosans_18_bold);
EpdFont notosans18ItalicFont(&notosans_18_italic);
EpdFont notosans18BoldItalicFont(&notosans_18_bolditalic);
EpdFontFamily notosans18FontFamily(&notosans18RegularFont, &notosans18BoldFont, &notosans18ItalicFont,
                                   &notosans18BoldItalicFont);

#endif  // OMIT_FONTS

EpdFont ui12RegularFont(&ubuntu_12_regular);  // UI 12 号 (旧 10pt/8pt 全字符烘焙字体已移除, 见下方注册段)
EpdFont ui12BoldFont(&ubuntu_12_bold);
EpdFontFamily ui12FontFamily(&ui12RegularFont, &ui12BoldFont);

// [2026-11-23] 电量/页码专用 10pt 子集字体 (ubuntu_10_digits.h):
//   含 空格/%/+/斜杠/0-9, rodata ~0.7KB, 未压缩 → 不进解压缓存、不占额外常驻 DRAM。
//   用途: 标题栏电量百分比、阅读页底部电量百分比与 "X/Y" 页码。
//   必须在全局作用域(不能用局部), 否则 insertFont 按值拷贝的 family 指针悬垂 → 渲染崩溃。
//   只画 ASCII, 不登记进 CJK 回退表 kCjkFallbackHostFontIds。
EpdFont ui10DigitsFont(&ubuntu_10_digits);
EpdFontFamily ui10DigitsFontFamily(&ui10DigitsFont);

// [2026-09-10] Flash-resident CJK UI 字体对象 (CROSSPOINT_CJK_FLASH_FONT):
//   必须放在全局作用域(与上方内置字体一致), 否则 setupDisplayAndFonts() 返回后这些
//   EpdFont/EpdFontFamily 局部对象被销毁, insertFont 按值拷贝的 family 内 regular/bold
//   指针悬垂, 渲染 CJK 时 use-after-free 崩溃(见该函数内 CJK 注册块)。宏关闭时 .h 未包含,
//   故一并跟 #ifdef 走。
#ifdef CROSSPOINT_CJK_FLASH_FONT
EpdFont notosanssc_ui_14_w400_font(&notosanssc_ui_14_w400);
EpdFont notosanssc_ui_14_w700_font(&notosanssc_ui_14_w700);
// [2026-12-02] e39p1_jan 恢复: JP 烘焙字体对象。同样必须全局作用域 —— 若放函数内,
//   setupDisplayAndFonts() 返回后对象销毁, insertFont 按值拷贝的 family 指针悬垂,
//   渲染日文时 use-after-free 崩溃(悬垂机制见上方 SC 注释)。宏关闭时 .h 未包含,
//   故一并跟 #ifdef 走(与 CROSSPOINT_CJK_FLASH_FONT 双重门控, 其余 env 零影响)。
#if defined(CROSSPOINT_ENABLE_JA)
EpdFont notosansjp_ui_14_w400_font(&notosansjp_ui_14_w400);
EpdFont notosansjp_ui_14_w700_font(&notosansjp_ui_14_w700);
#endif  // CROSSPOINT_ENABLE_JA
EpdFontFamily notosanssc_ui_14_family(&notosanssc_ui_14_w400_font, &notosanssc_ui_14_w700_font);
#if defined(CROSSPOINT_ENABLE_JA)
EpdFontFamily notosansjp_ui_14_family(&notosansjp_ui_14_w400_font, &notosansjp_ui_14_w700_font);
#endif  // CROSSPOINT_ENABLE_JA
#endif  // CROSSPOINT_CJK_FLASH_FONT

// 电源按钮按下时长测量用临时变量(ms 时间戳)
unsigned long t1 = 0;
unsigned long t2 = 0;

// =====================================================================
//  静默重启(Silent Restart)机制
//  用 RTC_NOINIT 内存：ESP.restart() 软重启后内容保留，但掉电丢失。
//  silentRebootMagic 是"魔数"标记，表示"本次是静默重启意图"；
//  silentRebootTarget 指明重启后去哪(主页/阅读器)。
// =====================================================================
RTC_NOINIT_ATTR uint32_t silentRebootMagic;
RTC_NOINIT_ATTR uint32_t silentRebootTarget;
constexpr uint32_t SILENT_REBOOT_MAGIC = 0xC1EAB007;         // 校验魔数
constexpr uint32_t SILENT_REBOOT_TARGET_HOME = 0;            // 目标：主页
constexpr uint32_t SILENT_REBOOT_TARGET_READER = 1;          // 目标：阅读器
constexpr uint32_t SILENT_REBOOT_TARGET_PHONE_TRANSFER = 2;  // 目标：Phone Transfer 页(Web 堆闸门触发)

// [WEB 低堆重启·防循环 2026-09-01] Web 服务堆闸门触发的静默重启专用计数(魔数+计数)。
//   背景: PhoneTransferActivity 里 /files 等 48KB 大页面把 DRAM 耗尽(low heap: skip)时,
//   触发静默重启回到本页。但若"重启后很快又耗尽"会形成无限重启, 故计数封顶:
//   5 分钟窗口(loop() 里 WEB_HEAP_RESTART_BUDGET_RESET_MS)内连续超过 WEB_HEAP_RESTART_MAX 次,
//   不再回 Phone Transfer, 退回主页交给用户处理; 稳定运行满 5 分钟则重置预算。
//   魔数作用: 冷启动时 RTC_NOINIT 是随机值, 必须靠魔数判定"计数可信", 否则首次触发会被垃圾值误伤。
RTC_NOINIT_ATTR uint32_t webHeapRestartMagic;
RTC_NOINIT_ATTR uint32_t webHeapRestartCount;
constexpr uint32_t WEB_HEAP_RESTART_MAGIC = 0xC1EAB008;          // 校验魔数
constexpr uint32_t WEB_HEAP_RESTART_MAX = 3;                     // 窗口内最大连续 Web 低堆重启次数
constexpr uint32_t WEB_HEAP_RESTART_BUDGET_RESET_MS = 300000UL;  // 稳定运行 5 分钟 -> 重置重启预算

// [VRCode BLE 失败重启 2026-09-14] NimBLE 建栈失败(BT 控制器 ~45KB 连续内部 RAM 分配不到)时,
//   VRCodeActivity 会写 NVS(reopnT=2) 后 silentRestart, 重启后路由块读到 type=2 直接重进配对页。
//   防"重进又失败又重启"死循环: 连续按此路径重启超过 VR_BLE_RESTART_MAX 次即退回主页交给用户;
//   建栈成功时 VRCodeActivity 调 vrcodeBleRestartBudgetReset() 清零计数(预算只统计连续失败)。
//   魔数作用与 webHeapRestart 同: 冷启动时 RTC_NOINIT 是随机值, 必须靠魔数判定计数可信。
RTC_NOINIT_ATTR uint32_t vrBleRestartMagic;
RTC_NOINIT_ATTR uint32_t vrBleRestartCount;
constexpr uint32_t VR_BLE_RESTART_MAGIC = 0xC1EAB009;  // 校验魔数(区别于 0xC1EAB008)
constexpr uint32_t VR_BLE_RESTART_MAX = 3;             // 最大连续"BLE 失败重启回 VR 页"次数

// [传书页低堆重启 2026-09-14] PhoneTransferActivity(type=3) / CrossPointWebServerActivity
//   (Computer Transfer 入口 type=4 / Other Transfer 流程 type=5) 起 Web 服务时, 释放 _prevFb
//   后 free heap 仍 < 20KB -> 写 NVS(reopnT=3/4/5) 后 silentRestart, 重启后路由块按 type
//   重进对应传书页。防死循环: 三类共用本预算, 连续超过 TRANSFER_RESTART_MAX 次退回主页;
//   任一 Web 服务启动成功时 transferRestartBudgetReset() 清零(预算只统计连续失败)。
RTC_NOINIT_ATTR uint32_t transferRestartMagic;
RTC_NOINIT_ATTR uint32_t transferRestartCount;
constexpr uint32_t TRANSFER_RESTART_MAGIC = 0xC1EAB00A;  // 校验魔数(区别于 008/009)
constexpr uint32_t TRANSFER_RESTART_MAX = 3;             // 最大连续"传书低堆重启"次数

// [U 盘静默重启 2026-11-03] UsbDiskTransferActivity 两类路径经 navPath==kNavUsbDisk 静默重启回 U 盘:
//   ① 低堆闸门: 进 U 盘时 largest < 8KB(堆严重碎片化) -> 静默重启重进(重启后堆全新必然过闸);
//   ② 会话中途崩溃(WDT/OOM)恢复: onEnter 已 recordNavigation(kNavUsbDisk), 崩溃重启后重进 U 盘
//      (USB 线还插着, 回到 U 盘比掉到设置页更贴近用户原意)。
//   防"重进又崩又重启"死循环: 连续超过 USB_DISK_RESTART_MAX 次退回主页; 会话正常退出(onExit)
//   时 usbDiskRestartBudgetReset() 清零(预算只统计连续异常)。魔数作用同上: 冷启动 RTC 是随机值,
//   靠魔数判定计数可信。
RTC_NOINIT_ATTR uint32_t usbDiskRestartMagic;
RTC_NOINIT_ATTR uint32_t usbDiskRestartCount;
constexpr uint32_t USB_DISK_RESTART_MAGIC = 0xC1EAB00C;  // 校验魔数(区别于 008/009/00A/00B)
constexpr uint32_t USB_DISK_RESTART_MAX = 3;             // 最大连续"U 盘静默重启回 U 盘"次数

// [EPUB 构建 OOM 重启 2026-10-23] EpubReaderActivity 的分段构建被 OOM abort guard 拒绝
//   (堆碎片化, largest < 14KB, 2026-11-25 从 16KB 降档)时: 预算内则静默重启回本书 —— 重启后堆全新, 构建必然有头寸。
//   防"失败→重启→再失败"死循环: 连续超过 READER_BUILD_RESTART_MAX 次退化为普通错误弹窗,
//   交给用户; 本次构建铺出 ≥1 页(pageCount>0, 含 partial)时 readerBuildRestartBudgetReset()
//   清零 [2026-11-25 放宽: 原"整章完整完成才清零"过苛 —— 增量构建几乎总以 suspend 收尾,
//   计数一旦消耗整天不清零; 扣预算只发生在零页 abort, 铺出页=恢复成功, 放宽不复活死循环]
//   (预算只统计连续失败)。魔数作用与 webHeapRestart 同: 冷启动 RTC_NOINIT 是随机值, 靠魔数判定计数可信。
RTC_NOINIT_ATTR uint32_t readerBuildRestartMagic;
RTC_NOINIT_ATTR uint32_t readerBuildRestartCount;
constexpr uint32_t READER_BUILD_RESTART_MAGIC = 0xC1EAB00B;  // 校验魔数(区别于 008/009/00A)
constexpr uint32_t READER_BUILD_RESTART_MAX = 2;             // 最大连续"构建 OOM 重启回本书"次数

// [TXT 索引构建借帧重启 2026-10-26][2026-10-27 扩展为 TXT+EPUB 开书失败共用] TxtReaderActivity 开书建
//   索引需借出 _prevFb(52KB)才能建完时, 构建完成后(索引已以 eofReached_=1 落盘)立即静默重启重开本书 ——
//   重启后堆全新、loadPageIndexCache 命中完整缓存(eofReached_=1)不再借帧, 差分快刷阅读会话。
//   [2026-10-27] ReaderActivity::onEnter 的 EPUB/MOBI 开书失败(loadEpub/loadMobi 返回 nullptr:
//   低堆 OOM / 解析失败等)也复用同一续开路由(type 11/12/13, 按扩展名分派格式无关)与同一预算;
//   EPUB 重开成功在 EpubReaderActivity::onEnter 顶部清零计数。防"重开→又借→又重启"死循环: 连续超过
//   TXT_BUILD_RESTART_MAX 次退化为回主页交给用户; 命中完整缓存/重开成功时 txtBuildRestartBudgetReset()
//   清零(预算只统计连续失败)。魔数作用与 readerBuildRestart 同: 冷启动 RTC_NOINIT 是随机值, 靠魔数判定计数可信。
RTC_NOINIT_ATTR uint32_t txtBuildRestartMagic;
RTC_NOINIT_ATTR uint32_t txtBuildRestartCount;
constexpr uint32_t TXT_BUILD_RESTART_MAGIC = 0xC1EAB00C;  // 校验魔数(区别于 008/009/00A/00B)
constexpr uint32_t TXT_BUILD_RESTART_MAX = 3;             // 最大连续"构建借帧重启重开"次数(正常只需 1 次)

// [导航记录 2026-09-20] 静默重启恢复用导航记录(路径 + 列表选中索引)。
//   存于 RTC_NOINIT: 存活于 ESP.restart()(与静默重启语义一致), 掉电丢失;
//   且位于 RTC 内存, 不计入 8-bit DRAM total —— 不影响堆大小, 符合 DRAM 铁律。
//   路径语义见 SilentRestart.h 的 kNav* 常量; navIndex=-1 表示非列表/无选中。
//   写入点: 各 Activity::onEnter / 跳转前(见 recordNavigation()); 读取点: setup() 路由块(仅 Silent 分支)。
RTC_NOINIT_ATTR char navPath[kNavPathMaxLen];  // 上次静默重启前所在界面路径(ASCII, 以 '\0' 结尾)
RTC_NOINIT_ATTR int32_t navIndex;             // 该界面为列表时选中的 0-based 索引(-1=非列表/无)

// 开机时"是冷启动/静默重启/快速唤醒"三选一，setup 里解析一次。
//  - Splash      : 冷启动/刷机/崩溃/普通重启 -> 显示开机动画
//  - Silent      : heap 整理的软重启(RTC 标志，掉电丢失)
//  - QuickResume : 从快速唤醒深度睡眠回来(SD 标志，掉电保留)
enum class BootResume : uint8_t {
  Splash,
  Silent,
  QuickResume,
};

// 一旦 enterDeepSleep() 决定睡，就锁成 true。深度睡眠是整片复位，
// 不会再返回，所以此标志不会被清除（直到唤醒复位）。
// 作用：防止当前 Activity 在退出时误触发 silentRestart() 把设备又唤醒。
static bool deepSleepInProgress = false;

// =====================================================================
//  blackFlashBeforeRestart —— 静默重启前把面板驱到纯黑(LUT_GC 黑闪全清)
//  【作用】所有 silentRestart* 在 ESP.restart() 前统一调用: 防止屏幕残留上一帧/鬼影。
//         [2026-11-06 噪点定位实验·白→黑 A/B] 原为 whiteFlashBeforeRestart(填白+GC, 修 QR 残影);
//         用户要求改回填黑, 对照"重启前白刷/黑刷是否影响撤场噪点"。
//         ⚠️ 已知回归风险: 重启后首帧走 LUT_SOFT(白驱 18 帧无黑 kick), 对纯黑底欠驱动,
//         QR 残影可能回归(今晨白刷修复的就是这个); 若回归, 补偿方案 = 重启后首屏改走 GC。
//  【机制】forceFullClearNext() 同时置 _forceFullClear(非 baseless 走 GC 分支)与 _forceGcNext
//         (baseless 降级分支据此跳过白刷预约 → 真·GC); 填黑当前帧缓冲(memset, 不 malloc)使终态=黑。
//  【低内存安全】仅操作已分配的帧缓冲 + 阻塞全刷, 不 malloc 52KB(避免 clearToBlack 的 malloc 失败);
//         帧缓冲为 null(屏未初始化/异常)时直接跳过, 不拖死重启。
//  【入参】无。
//  【返回值】无(void)。
// =====================================================================
static void blackFlashBeforeRestart() {
  uint8_t* fb = display.getFrameBuffer();
  const uint32_t fbSize = display.getBufferSize();
  if (fb && fbSize > 0) {
    display.forceFullClearNext();                  // 置 LUT_GC 全清标志(baseless/非 baseless 均走 GC, 非 SOFT)
    memset(fb, 0x00, fbSize);                      // 0x00 = 黑(e39p1 UC8279, 与 clearToBlack 同值)
    display.displayBuffer(HalDisplay::FULL_REFRESH); // 阻塞至 BUSY 完成, 纯黑底真实上屏后再 ESP.restart()
  }
}

// =====================================================================
//  silentRestart —— 静默重启回主页（整理堆碎片）
//  【作用】通过 ESP.restart() 软重启设备，并利用 RTC_NOINIT 内存里的
//          silentRebootMagic / silentRebootTarget 标志，让重启后直达主页
//          （而非重播开机动画）。用于运行久了 heap 碎片化时"整理"内存。
//  【入参】skipBlackFlash —— false(默认): 重启前 blackFlashBeforeRestart() GC 纯黑底清残留/鬼影(绝大多数调用点);
//         true: 跳过黑刷(由 SettingsActivity 在弹 toast 后调用, 让 toast 作为重启前最后一帧, 避免黑屏盖掉提示)。
//  【返回值】无（void）；调用 ESP.restart() 后不会返回。
//  【关键调用】GUI.drawPopup() 画"加载中"弹窗避免黑屏；ESP.restart() 软重启。
// =====================================================================
void silentRestart(bool skipBlackFlash) {
  if (deepSleepInProgress) return;                 // 睡眠优先，不重启
  silentRebootTarget = SILENT_REBOOT_TARGET_HOME;  // 目标=主页(仅当 navPath 为空时路由回主页的兜底)
  silentRebootMagic = SILENT_REBOOT_MAGIC;         // 置魔数标记
  // [2026-10-14 诊断修正] 原日志写死 "target=home" 是误导: 实际重启去向由调用方在重启前写入的
  //   navPath 决定(见 setup() 路由块: navPath 非空则按其分支跳转, 仅 navPath 空才回主页)。
  //   此处改打印真实 navPath, 便于现场确认究竟回哪个界面(如本应回设置的场景应显示 "settings")。
  LOG_DBG("MAIN", "Silent restart (navPath=\"%s\", rebootTarget=HOME fallback)", navPath);
  // GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));  // 画"加载中"弹窗，避免黑屏误触
  delay(50);      // 等弹窗刷出
  if (!skipBlackFlash) blackFlashBeforeRestart();  // [2026-11-06 噪点实验] 重启前 GC 纯黑底清残留/鬼影(白→黑 A/B, 见函数头注释); skipBlackFlash=true 时跳过(让 toast 作最后一帧)
  ESP.restart();  // 作用: 软重启，不丢 RTC_NOINIT 内存（保留静默重启标志）
}

// =====================================================================
//  silentRestartToReader —— 静默重启回阅读器
//  【作用】与 silentRestart() 同机制，但目标置为"阅读器"，重启后直接
//          恢复上次打开的 EPUB。
//  【入参】无
//  【返回值】无（void）；ESP.restart() 后不返回。
// =====================================================================
void silentRestartToReader() {
  if (deepSleepInProgress) return;
  silentRebootTarget = SILENT_REBOOT_TARGET_READER;  // 目标=阅读器
  silentRebootMagic = SILENT_REBOOT_MAGIC;
  LOG_DBG("MAIN", "Silent restart (target=reader)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  // [2026-11-02 修复C] 不再 GC 黑刷: EPUB 静默重启=重开本书, 重启后 FreeInkDisplay 的开机首屏白底全清
  //   (_firstDisplaySinceBoot, 见 FreeInkDisplay.cpp displayBuffer baseless 分支) 会把面板驱成干净白底+内容,
  //   黑刷既拖长黑屏(~880ms)又制造清不掉的黑底残影。改为白刷(填白帧缓冲 + 白闪 ~600ms), 不黑且更短,
  //   与重开后的白底首帧一致。沿用 blackFlashBeforeRestart 的"只操作已分配帧缓冲 + 阻塞全刷"安全约束。
  uint8_t* fb = display.getFrameBuffer();
  const uint32_t fbSize = display.getBufferSize();
  if (fb && fbSize > 0) {
    memset(fb, 0xFF, fbSize);                      // 0xFF = 白(e39p1 UC8279, 与 clearToBlack 的 0x00 相对)
    display.forceSoftClearNext();                   // 预约白刷(LUT_SOFT), 与 baseless 默认同语义
    display.displayBuffer(HalDisplay::FULL_REFRESH); // 阻塞至 BUSY 完成, 干净白底真实上屏后再 ESP.restart()
  }
  ESP.restart();  // 作用: 软重启，保留 RTC_NOINIT 里的静默重启目标标记（=阅读器）
}

// =====================================================================
//  silentRestartToPhoneTransfer —— 静默重启回 Phone Transfer 页(手机扫码传书)
//  【作用】Web 服务堆闸门(CrossPointWebServer::sendProgmemChunks 里 low heap 分支)
//          检测到 DRAM 不足以发大页面时调用：软重启整理堆碎片，重启后跳过开机动画、
//          直达 Phone Transfer 页(重新连 Wi-Fi、起 Web 服务、出 QR 码)。
//          同时做防循环计数(见 WEB_HEAP_RESTART_MAX 注释)，避免"一进页就重启"死循环。
//  【入参】reason —— 触发来源描述字符串(写入 RTC 日志环, 重启后 getLastLogs() 可查)。
//  【返回值】无（void）；ESP.restart() 后不返回。
//  【关键调用】GUI.drawPopup() 画"加载中"弹窗(走静态帧缓冲, 不占堆)；ESP.restart() 软重启。
// =====================================================================
void silentRestartToPhoneTransfer(const char* reason) {
  if (deepSleepInProgress) return;  // 睡眠优先，不重启
  // 冷启动时 RTC_NOINIT 计数是随机值(魔数对不上) -> 先复位为 0 再累加
  if (webHeapRestartMagic != WEB_HEAP_RESTART_MAGIC) webHeapRestartCount = 0;
  ++webHeapRestartCount;                                     // 防循环计数 +1(开机路由据此封顶)
  webHeapRestartMagic = WEB_HEAP_RESTART_MAGIC;              // 打上"计数可信"魔数
  silentRebootTarget = SILENT_REBOOT_TARGET_PHONE_TRANSFER;  // 目标=Phone Transfer 页
  silentRebootMagic = SILENT_REBOOT_MAGIC;                   // 置静默重启标记(跳过开机动画)
  LOG_ERR("WEB", "low heap -> silent restart #%u (target=PhoneTransfer, %s)", webHeapRestartCount,
          reason ? reason : "unspecified");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));  // 画"加载中"弹窗，避免黑屏误触
  delay(50);                                       // 等弹窗刷出
  blackFlashBeforeRestart();                       // [2026-11-06 噪点实验] 重启前 GC 纯黑底清残留/鬼影(白→黑 A/B, 见函数头注释)
  ESP.restart();                                   // 作用: 软重启，不丢 RTC_NOINIT 内存（保留目标标记 + 防循环计数）
}

// =====================================================================
//  vrcodeBleRestartBudgetReset —— 清零"VRCode BLE 失败重启"预算计数
//  【作用】VRCodeActivity 的 NimBLE 建栈成功后调用(main.cpp 的 RTC_NOINIT
//          vrBleRestartCount 归零)。预算只统计【连续】失败重启 —— 建栈成功
//          说明堆已恢复健康, 计数归零; 下次再失败从 1 重新数, 不会累积误伤
//          (如"失败一次重启成功"后, 用户手动再进 VR 页失败, 仍可享受完整预算)。
//          冷启动(计数随机/魔数对不上)时无需动作: 路由块触发前会自行归零。
//  【入参】无
//  【返回值】无(void)
//  【关键调用】无(纯 RTC_NOINIT 写, 不碰 NVS/堆)
// =====================================================================
void vrcodeBleRestartBudgetReset() {
  if (vrBleRestartMagic == VR_BLE_RESTART_MAGIC && vrBleRestartCount != 0) {
    vrBleRestartCount = 0;
    LOG_DBG("MAIN", "VR BLE restart budget reset (NimBLE stack up)");
  }
}

// =====================================================================
//  transferRestartBudgetReset —— 清零"传书页低堆重启"预算计数
//  【作用】PhoneTransferActivity / CrossPointWebServerActivity 的 Web 服务
//          启动成功后调用(RTC_NOINIT transferRestartCount 归零)。type=3/4/5
//          共用该预算, 只统计【连续】失败重启 —— 服务起来说明堆已恢复健康,
//          计数归零; 下次再不足从 1 重新数, 不会累积误伤。
//          冷启动(计数随机/魔数对不上)时无需动作: 路由块触发前会自行归零。
//  【入参】无
//  【返回值】无(void)
//  【关键调用】无(纯 RTC_NOINIT 写, 不碰 NVS/堆)
// =====================================================================
void transferRestartBudgetReset() {
  if (transferRestartMagic == TRANSFER_RESTART_MAGIC && transferRestartCount != 0) {
    transferRestartCount = 0;
    LOG_DBG("MAIN", "Transfer restart budget reset (web server up)");
  }
}

// =====================================================================
//  usbDiskRestartBudgetReset —— 清零"U 盘静默重启"预算计数
//  【作用】UsbDiskTransferActivity 会话【正常退出】(onExit: Back 键干净收尾,
//          endUsbSession + 日志落盘都完成)后调用(RTC_NOINIT usbDiskRestartCount
//          归零)。预算只统计【连续】异常重启 —— 低堆闸门重进失败 / 会话中途崩溃
//          被 kNavUsbDisk 拽回又崩; 正常退出说明会话完整走完, 计数归零, 下次再
//          异常从 1 重新数。冷启动(计数随机/魔数对不上)时无需动作: 路由块触发前
//          会自行归零。
//  【入参】无
//  【返回值】无(void)
//  【关键调用】无(纯 RTC_NOINIT 写, 不碰 NVS/堆)
// =====================================================================
void usbDiskRestartBudgetReset() {
  if (usbDiskRestartMagic == USB_DISK_RESTART_MAGIC && usbDiskRestartCount != 0) {
    usbDiskRestartCount = 0;
    LOG_DBG("MAIN", "U-disk restart budget reset (session exited cleanly)");
  }
}

// =====================================================================
//  readerBuildRestartBudgetConsume —— 消耗一次"EPUB 构建 OOM 重启"预算
//  【作用】EpubReaderActivity 的分段构建因堆碎片化被 OOM abort guard 拒绝时调用:
//          预算未耗尽则计数 +1 并返回 true(调用方随即静默重启回本书 —— 重启后堆
//          全新, 构建必然有头寸); 已耗尽返回 false(调用方退化为普通错误弹窗, 防
//          "失败→重启→再失败"死循环)。冷启动(魔数对不上)先立魔数归零再累加。
//  【入参】无
//  【返回值】bool —— true=预算已消耗, 允许本次重启; false=预算耗尽, 不得重启。
//  【关键调用】无(纯 RTC_NOINIT 写, 不碰 NVS/堆)
// =====================================================================
bool readerBuildRestartBudgetConsume() {
  if (readerBuildRestartMagic != READER_BUILD_RESTART_MAGIC) {
    readerBuildRestartMagic = READER_BUILD_RESTART_MAGIC;  // 冷启动残留随机值 -> 先立魔数
    readerBuildRestartCount = 0;
  }
  if (readerBuildRestartCount >= READER_BUILD_RESTART_MAX) return false;
  ++readerBuildRestartCount;
  LOG_INF("MAIN", "Reader build restart budget consumed (#%u/%u)",
          readerBuildRestartCount, READER_BUILD_RESTART_MAX);
  return true;
}

// =====================================================================
//  readerBuildRestartBudgetReset —— 清零"EPUB 构建 OOM 重启"预算计数
//  【作用】本次章节构建铺出 ≥1 页(section->pageCount>0, 含 partial)后由 EpubReaderActivity
//          调用: [2026-11-25 放宽] 原"整章完整完成(Section::isBuildComplete)才清零"过苛 ——
//          增量构建几乎总以 suspend 收尾, 计数一旦消耗整天不清零。扣预算只发生在零页 abort,
//          铺出页 = 恢复成功, 清零不可能复活无限重启; 下次再 OOM 从 1 重新数。
//          冷启动(计数随机/魔数对不上)时无需动作。
//  【入参】无
//  【返回值】无(void)
//  【关键调用】无(纯 RTC_NOINIT 写)
// =====================================================================
void readerBuildRestartBudgetReset() {
  if (readerBuildRestartMagic == READER_BUILD_RESTART_MAGIC && readerBuildRestartCount != 0) {
    readerBuildRestartCount = 0;
    LOG_DBG("MAIN", "Reader build restart budget reset (section built)");
  }
}

// =====================================================================
//  txtBuildRestartBudgetReset —— 清零"TXT 构建借帧重启"预算计数
//  【作用】TxtReaderActivity 重开命中完整缓存(loadPageIndexCache 见 eofReached_=1, 不再借帧)后
//          调用: 重开成功说明本次借帧重启已闭环, 计数归零; 下次再需借帧重启从 1 重新数(预算只统计连续失败)。
//          冷启动(计数随机/魔数对不上)时无需动作。
//  【入参】无
//  【返回值】无(void)
//  【关键调用】无(纯 RTC_NOINIT 写)
// =====================================================================
void txtBuildRestartBudgetReset() {
  if (txtBuildRestartMagic == TXT_BUILD_RESTART_MAGIC && txtBuildRestartCount != 0) {
    txtBuildRestartCount = 0;
    LOG_DBG("MAIN", "TXT build restart budget reset (reopen hit full cache)");
  }
}

// ---------------------------------------------------------------------------
//  ensureSdReadyForReopen —— 静默重启"续开"前置: SD 未挂载则补挂 + 补恢复 SD 后端数据。
//
// 【作用】静默重启后 SD mount 被设计推迟到 HomeActivity 后台轮询(boot 不 probe SD), 而
//         reopen type(6/7/8/11/12/13) 续开的目标都在 SD 上、16/17/19 的下载/列表也要落盘,
//         18(Wi-Fi) 虽不吃 SD 但需要卡上的中文 UI 字体 —— 都必须先补挂载。挂载成功后还必须补做
//         两件"SD 就绪后恢复"(与 HomeActivity 挂载回调 / Activity::requireSdCard 同口径):
//           ① 补读 SD 后端 store: APP_STATE / RECENT_BOOKS / KOREADER / OPDS 的 loadFromFile()
//             (setup() 阶段因卡未就绪被跳过; 且本函数挂载后 HomeActivity 轮询见 ready()==true 会
//             直接短路, 这批数据此后再无机会补读 —— 首页"继续阅读"会一直空白到下次重启);
//           ② sdFontSystem.begin(renderer) 重扫并按名加载 SD 字体(NotoSansSC)。
//             【②是本次修复的关键】缺它时阅读器回退内置字体(行高 45 ≠ SD 字体 48) → index.bin
//             缓存 linesPerPage 校验失败("Cache lines per page mismatch, rebuilding")→ 借帧重建
//             重启重开后竟然又全量重建 ~17s + 弹窗/跳转反复白闪(用户实测 log)。
//             [2026-11-13 中文 SSID 补充] ②对【所有】动态 CJK 文本都关键: setupUiFallbacks()
//             会把 fallbackFontMap_[UI_12_FONT_ID] 从开机注册的 flash 烘焙小字库(仅 ~778 个
//             UI 文案用字)覆盖成 SD 全量字库(2 万+字形), 中文 Wi-Fi SSID / 书名 / 文件名靠它。
//             且 GfxRenderer 的 cjkFallbackMissHook_ 只认"结构性缺失"(fallbackFontMap_ 无条目),
//             flash 条目在时恒短路(hasRegisteredSdFallback()==true), 不会自动兜底 → 必须显式 begin。
// 【入参】无。
// 【返回值】true = SD 已就绪(可能刚挂载), 可继续续开; false = 无卡/挂载失败, 调用方应回主页兜底。
//          注: Wi-Fi(18) 分支特意【忽略】false —— 配网不吃 SD, 无卡也必须能进。
// ---------------------------------------------------------------------------
static bool ensureSdReadyForReopen() {
  if (Storage.ready()) {
    // [2026-11-13 中文 SSID 修复] 卡已挂上但字库从没扫过的窗口: boot 期 setupDisplayAndFonts()
    //   (:1057) 那次 begin() 被 SdCardFontSystem.cpp:129 的 Storage.ready() 闸门跳过, 而
    //   静默重启直进功能页时根本不经过 HomeActivity.cpp:126 的 fontsDiscovered() 兜底。
    //   与 HomeActivity 同口径补一次 begin(): discover() + 按名加载字族/自动选 CJK 家族 +
    //   setupUiFallbacks()。fontsDiscovered() 已为真时零开销直接放行(不重复扫卡/不重复加载)。
    if (!sdFontSystem.fontsDiscovered()) {
      LOG_INF("SD", "SD ready but fonts not discovered; catch-up begin() for CJK UI text");
      sdFontSystem.begin(renderer);
    }
    return true;
  }
  if (!Storage.begin()) return false; // 作用: HalStorage::begin() -> bool, 完整重挂一遍; 无卡/卡坏返回 false
  LOG_INF("SD", "Card mounted on demand (silent-reboot reopen); reloading SD-backed stores");
  APP_STATE.loadFromFile();      // 应用运行状态(上次打开的书、导航路径…)
  RECENT_BOOKS.loadFromFile();   // 最近阅读列表
  KOREADER_STORE.loadFromFile(); // KOReader 同步凭据
  OPDS_STORE.loadFromFile();     // OPDS 服务器列表
  sdFontSystem.begin(renderer);  // 重扫 SD 字体并按名加载(内部 Storage.ready() 闸门此刻已通过)
  return true;
}

// [SDFCATCHUP 内存打点] catch-up 三段(挂载前 / 挂载后 / 字库加载后)的堆水位。
// 作用: 真机日志里直接看到每一段各花多少 free / largest —— 用来核对"精简版是否真的只花 ~8KB"。
// largest 用 esp_heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)(与主循环 [MEM] 日志同口径)。
static void logSdFontCatchUpMem(const char* tag, const char* stage) {
  LOG_INF("MAIN", "[SDFCATCHUP] %s/%s free=%u largest=%u", tag, stage,
          (unsigned)ESP.getFreeHeap(),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

// ---------------------------------------------------------------------------
// ensureSdFontsForUiOnlyReopen —— "页面本身不吃 SD 功能, 但中文 UI 依赖 SD 字体 fallback"
// 的轻量 catch-up(2026-11-24 静默重启字体回落修复 + 同日内存精简)。
// 【适用范围·2026-11-24 用户拍板后收窄】只剩 VRCode 扫码绑定/配网(×3)与设置页(×1)。
//   【传书三页(手机/电脑/热点)已完全不调用】—— 用户权衡后定稿: 传书页中文走开机 flash
//   烘焙简体字(NOTOSANSSC_UI_14), 零 SD 占用, largest 恢复 30.9KB(1.3.0 水平)。
//   理由与两轮实测数据见 PhoneTransfer 分支注释: 全量 26KB → largest 6.9KB;
//   UI-only 单实例仍 20.4KB → largest 仅 16.9KB, 都把 Web /files 的 20KB 闸门逼到 503。
// 【问题】静默重启直进的 VRCode/设置页: boot 期 setupDisplayAndFonts() 的 begin() 被
//   SdCardFontSystem.cpp:129 的 Storage.ready() 闸门跳过 + 本路径不经过 HomeActivity
//   的 fontsDiscovered() 兜底 → fallbackFontMap_[UI_12_FONT_ID] 停留在开机 flash 烘焙
//   小字库(仅 ~778 个 UI 文案用字), 超出的中文回落内置字体 —— 用户实测: 切换 SD 字体后
//   静默重启直达"扫码绑定设备"页, 标题/步骤文案变回内置字体。
// 【精简·2026-11-24】不走 ensureSdReadyForReopen()(那是"续开阅读器"的通用前置, 会补读
//   4 个 SD store + 装 reader/14/16pt 三实例 ≈26KB)。改为: 只挂 SD + beginUiOnly()
//   只装 14pt 单实例 + 不碰 store/NVS。单实例经 loadFamilyUiOnly 的轻量 advance 缓存
//   (768→192 条 + 跳过 SD 恢复)再省 ≈9KB: 实测 15.1KB → ≈6KB。
// 【软失败】挂载/加载失败只打日志、不阻断路由 —— 这些页面不吃 SD 功能, 无卡的用户也必须能进
//   (只是 CJK 显示退回 flash 字体)。
// 【堆余量闸门】动手前先算"够不够": 轻量后的固定开销(字库 ≈6KB + 挂载/discover, 取上界 24KB)
//   之后必须仍留得下后续重栈(BLE ≈40KB)的余量, 否则直接放弃 catch-up(软失败 → 中文回落
//   flash 烘焙 CJK, 功能无损, 仅字体外观不同)。开机 fresh reboot 时 free ≈150KB → 放行。
// 【入参】tag —— 日志标签(标识调用分支)。
// 【返回值】无(void); 软失败不阻断, 调用方无需判返回值。
// ---------------------------------------------------------------------------
static void ensureSdFontsForUiOnlyReopen(const char* tag) {
#ifndef E39P1_NO_SD
  if (SETTINGS.sdFontFamilyName[0] == '\0') {
    LOG_INF("MAIN", "No SD font configured; skip on-demand SD mount for %s", tag);
    return;
  }
  // [堆余量闸门] 轻量后固定开销 + 后续重栈余量; 不够就放弃(软失败, 走 flash 烘焙 CJK)。
  constexpr uint32_t kSdFontCatchUpCost    = 24 * 1024; // 轻量字库 ≈6KB + SD 挂载/discover 上界
  constexpr uint32_t kSdFontCatchUpReserve = 96 * 1024; // 留给后续 BLE 的余量
  const uint32_t freeNow = ESP.getFreeHeap();
  if (freeNow < kSdFontCatchUpCost + kSdFontCatchUpReserve) {
    LOG_INF("MAIN", "Heap too tight for SD font catch-up (%u bytes free < %u required); "
                    "CJK UI text falls back to flash font for %s",
            (unsigned)freeNow, (unsigned)(kSdFontCatchUpCost + kSdFontCatchUpReserve), tag);
    return;
  }
  // ① SD 挂载: 读 .cpfont 必须。只挂载, 【不】补读 4 个 SD store(UI-only 页面不需要)。
  logSdFontCatchUpMem(tag, "pre-mount");
  if (!Storage.ready()) {
    if (!Storage.begin()) {
      LOG_INF("MAIN", "SD mount failed for %s reopen; CJK UI text falls back to flash font", tag);
      return;
    }
  }
  logSdFontCatchUpMem(tag, "post-mount");
  // ② 精简加载: 只装 14pt 一个实例(轻量 advance 缓存后 ≈6KB), 不装 reader 尺寸、
  //    不装 16pt、不碰 store/NVS。
  if (!sdFontSystem.beginUiOnly(renderer)) {
    LOG_INF("MAIN", "SD font UI-only load failed for %s; CJK UI text falls back to flash font", tag);
    return;
  }
  logSdFontCatchUpMem(tag, "post-font");
#else
  (void)tag;
#endif
}

// =====================================================================
//  recordNavigation —— 记录当前界面路径 + 列表选中索引(静默重启恢复用)
//  【作用】把当前界面路径(path)与列表选中索引(index)写入 RTC_NOINIT 全局 navPath/navIndex,
//         供 setup() 路由块在静默重启后据此恢复到"重启前最后所在界面"。path 来自 SilentRestart.h
//         的 kNav* 常量(如 kNavComputerTransfer); index 为该界面是列表时的 0-based 选中项,
//         非列表/无选中传 -1。截断保护: 超长 path 只拷贝前缀并补 '\0'。
//  【入参】path —— 界面路径常量(ASCII); index —— 列表选中项索引(-1=非列表/无选中)。
//  【返回值】无(void); 写入 RTC_NOINIT(掉电丢失, 静默重启保留)。
// =====================================================================
void recordNavigation(const char* path, int index) {
  if (path) {
    strncpy(navPath, path, static_cast<size_t>(kNavPathMaxLen) - 1);
    navPath[kNavPathMaxLen - 1] = '\0';
  } else {
    navPath[0] = '\0';
  }
  navIndex = index;
  LOG_DBG("NAV", "recordNavigation: path=%s index=%d", navPath, index);
}

// =====================================================================
//  clearNavigationRecord —— 清空 RTC 导航记录(供"写 reopen type 后静默重启"的入口用)
//  【作用】把 navPath 清空(navIndex 置 -1), 使 setup() 静默重启路由块跳过"恢复上一界面"
//         (navPath==kNavSettings 等)分支, 落到末尾按 NVS reopen type 的分支。
//         [2026-11-10 修复传输入口] 设置→传输方式三分支(手机/电脑/热点传书)先写 reopen
//         type=3/4/5 再 silentRestart(); 若不清 navPath(此时="settings", 由设置页/子页 onExit
//         的 recordNavigation 写入), 路由会先命中 navPath==kNavSettings 分支回设置列表 ——
//         reopen type 被抢跑, 实测现象 = 点"手机传书"黑刷重启后回到设置页而非传书页。
//  【入参】无。
//  【返回值】无(void); 仅改 RTC_NOINIT 内存, 不落 NVS。
// =====================================================================
void clearNavigationRecord() {
  navPath[0] = '\0';
  navIndex = -1;
  LOG_DBG("NAV", "clearNavigationRecord: nav record cleared");
}

// =====================================================================
//  waitForPowerRelease —— 阻塞等待电源键松开
//  【作用】setup() 末尾调用，确保离开初始化前电源键已释放，避免后续
//          loop() 把"仍按住"误判为一次新的按键事件。
//  【入参】无
//  【返回值】无（void）；返回时电源键已松开。
//  【关键调用】gpio.update() 刷新按键状态；gpio.isPressed(BTN_POWER) 判是否仍按住。
// =====================================================================
void waitForPowerRelease() {
  gpio.update();
  while (gpio.isPressed(HalGPIO::BTN_POWER)) {  // 电源键仍按住？
    delay(50);
    gpio.update();  // 持续刷新状态
  }
}

// 睡眠帧缓存文件路径(存放熄屏前画面，用于快速唤醒"保留帧")
constexpr char SLEEP_FRAME_FILE[] = "/.aireader/sleep_frame.bin";

// 电源键长按阈值(休眠/唤醒切换专用):只识别长按,短按不触发任何电源行为。
// 统一用固定值,不再借用 SETTINGS.getPowerButtonDuration()(对 SLEEP 模式会返回 10ms,
// 导致"按下即睡/唤醒判定过短"的拖沓与误触)。
// [2026-08-24] 由 500ms 调大到 1000ms: 500ms 太接近"人手轻点"时长, 短按与长按的边界模糊,
// 用户本意轻点却因按住略超 500ms 误触休眠; 1000ms 与短按拉开明显间隔, 二者不易同时触发。
constexpr unsigned long POWER_LONG_PRESS_MS = 1000;
constexpr unsigned long POWER_OFF_LONG_PRESS_MS = 1500;  // [2026-10-06] 主动关机长按阈值: 用户要求按住电源键 GPIO15(active-low, GPIO15=0=按下) 1.5 秒才触发深度休眠关机; 与开机唤醒校验的 1s(POWER_LONG_PRESS_MS) 解耦, 避免唤醒变慢

// =====================================================================
//  saveSleepFrameBuffer —— 保存当前帧缓冲到 SD（供 QuickResume 恢复）
//  【作用】把渲染器当前的整帧像素写入 SD 卡 /.crosspoint/sleep_frame.bin，
//          使深度睡眠唤醒后能快速恢复熄屏前的画面（QuickResume）。
//  【入参】无
//  【返回值】无（void）；文件打开/写入失败则静默返回。
//  【关键调用】Storage.openFileForWrite() 建/写文件；renderer.getFrameBuffer()
//             取帧指针；renderer.getBufferSize() 取帧字节数（例：768x600
//             单色屏 ≈ 57600 字节）。
// =====================================================================
static void saveSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForWrite("SLP", SLEEP_FRAME_FILE, file)) return;  // 打开失败直接返回
  file.write(renderer.getFrameBuffer(), renderer.getBufferSize());       // 写入整帧
  file.close();
}

// =====================================================================
//  loadSleepFrameBuffer —— 从 SD 读回睡眠帧
//  【作用】把 /.crosspoint/sleep_frame.bin 读入显示缓冲；用于 QuickResume
//          唤醒后恢复熄屏前画面。
//  【入参】无
//  【返回值】bool：读取成功且字节数 == 显示缓冲大小 → true；
//                  文件缺失/损坏/字节数不符 → false（并删除坏文件）。
//  【关键调用】display.getFrameBuffer() 取目标缓冲；display.getBufferSize()
//             取期望字节数（例：768x600 屏 = 57600 字节）。
// =====================================================================
static bool __attribute__((unused)) loadSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForRead("SLP", SLEEP_FRAME_FILE, file)) return false;  // 打不开 -> false
  const size_t bufferSize = display.getBufferSize();                          // 期望字节数
  const size_t bytesRead = file.read(display.getFrameBuffer(), bufferSize);   // 读入显示缓冲
  file.close();
  if (bytesRead != bufferSize) {       // 字节数对不上 -> 文件损坏
    Storage.remove(SLEEP_FRAME_FILE);  // 删除坏文件
    return false;
  }
  Storage.remove(SLEEP_FRAME_FILE);  // 正常读取后也删掉(一次性使用)
  return true;
}

// =====================================================================
//  floatEpdPinsForDeepSleep —— 深度睡眠前把 EPD SPI/控制脚浮空(高阻)
//  【作用】深度睡眠期间屏 IC 失电(GPIO12 被 holdRailOff 锁 LOW), 若 SCK/MOSI/CS#/DC#/RST#
//          仍保持输出高电平, 3.3V 会经 0Ω 跳线灌进失电屏 IC 的 ESD 保护二极管
//          (屏 VDD=0V → 二极管正偏), 每脚漏几十 µA。把 6 根脚全部设为
//          纯输入(高阻)+关上下拉 = 无驱动 = 无灌流路径, 深睡漏电归零。
//  【入参】无。引脚取自 BoardConfig::ACTIVE.display(sclk/mosi/cs/dc/rst/busy), 不写死编号。
//  【返回值】无(void)。
//  【恢复】无需显式恢复——唤醒后 setup()→display.begin()→EpdBus::begin() 会把
//          全部 6 脚重新 pinMode(SPI.begin + cs/dc/rst OUTPUT + busy INPUT),
//          并先 gpio_hold_dis(powerEnable) 释放屏供电脚再上电(见 EpdBus.cpp:45-63)。
//  【时序】必须在 display.deepSleep()(发 0x07 命令走 SPI)之后调用; 放在
//          powerManager.startDeepSleep() 之前(其内部 powerDownRailsForSleep 才切 GPIO12)。
//  【注意】不碰 display.powerEnable(GPIO12)——它由 powerDownRailsForSleep 的
//          holdRailOff 统一 hold LOW, 此处重复操作会破坏其 hold 语义。
// =====================================================================
static void floatEpdPinsForDeepSleep() {
  const auto& d = BoardConfig::ACTIVE.display;
  const int8_t pins[] = {d.sclk, d.mosi, d.cs, d.dc, d.rst, d.busy};
  for (int8_t p : pins) {
    if (p < 0) continue;  // PIN_UNASSIGNED(-1) 跳过, 板子没接的脚不操作
    const gpio_num_t g = static_cast<gpio_num_t>(p);
    gpio_hold_dis(g);                        // 作用: 先解除可能残留的 hold, 否则方向写不进去
    gpio_set_direction(g, GPIO_MODE_INPUT);  // 作用: 设为纯输入 = 输出驱动器断开 = 高阻
    gpio_pullup_dis(g);                      // 作用: 关内部上拉(否则经上拉电阻到 VDD 仍漏)
    gpio_pulldown_dis(g);                    // 作用: 关内部下拉
  }
  LOG_DBG("PWR", "EPD pins floated (high-Z) for deep sleep");
}

// =====================================================================
// closeGsensorI2cForDeepSleep —— 睡前对 G-sensor(加速度计) I2C 总线做一次显式"断电关"操作
// 【作用】把 MXC6655XA 加速度计的 I2C 两根线在深度睡眠前显式关闭:
//           I2C_SCL1(GPIO2=RTC_GPIO2) / I2C_SDA1(GPIO3=RTC_GPIO3)
//         "关闭"的含义(结合硬件):
//           ① ESP32 侧: 输出驱动器断开(GPIO_MODE_INPUT) + 摘内部上下拉
//              → 两根线从 ESP32 角度变成"不连接"(高阻), 不再驱动任何电平。
//           ② G-sensor 侧: 深度睡眠时 VBAT_3P3 电源域整体断电,
//              MXC6655XA 芯片自身没电了(硬件自动, 不需软件操作)。
//           → 双保险: 两端都静了, 总线上无电流、无通信。
// 【为什么主动拉低而不是高阻释放?】
//   本板 G-sensor 的 VBAT_3P3 电源域在深度睡眠整体断电(见②), 连在其上的外部上拉电阻也失电,
//   总线两端(ESP32 侧 + G-sensor 侧)在深睡中都失去驱动 → 线浮空。浮空 I/O 会经 ESD 钳位二极管
//   漏电, 反而不省电。故改为 ESP32 侧主动 OUTPUT 0 把三脚钳在 GND(强拉低), 给浮空线一个确定低电平。
//   (对比 TP I2C: 其上拉在常供电域, 高阻释放后由外部上拉顶到 3.3V 空闲态即可, 无需强拉低。)
//   【注意】此处为隔离前"预钳低"; esp_sleep_config_gpio_isolate() 会清 hold, 真正穿透深睡的锁存在
//   freeink PowerManager::deepSleepUntilPowerButton() 的 isolate 之后重做(仿 TP_RST# 模式)。
// 【入参】无。
// 【返回值】无(void)。
// 【引脚依据】e39p1 原理图: I2C_SCL1=GPIO2(RTC_GPIO2), I2C_SDA1=GPIO3(RTC_GPIO3);
//             参考工程 accel_test.cpp: SDA=3/SCL=2/INT=14。
// =====================================================================
static void closeGsensorI2cForDeepSleep() {
  // 【作用】深睡前把 G-sensor(加速度计) I2C 三脚主动拉低钳位(而非高阻释放, 原因见函数头)。
  //   【注意】此处是"隔离前预钳低"; PowerManager::deepSleepUntilPowerButton() 里的
  //   esp_sleep_config_gpio_isolate() 会清 hold, 真正穿透深睡的锁存在 SDK isolate 之后重做。
  // [2026-12-03 撤回] r10 曾把数组改为 {2,1,13,18,21,16}(r10 加速度计挪脚), 随"全套 r10
  //   适配导致屏幕不动"一并回退旧板数组; 仅 SDMMC 引脚保留 r10 映射(与本函数无关)。
  const gpio_num_t gsPins[] = {GPIO_NUM_3,    // I2C_SDA1: G-sensor 数据线
                               GPIO_NUM_2,    // I2C_SCL1: G-sensor 时钟线
                               GPIO_NUM_14,   // ACCEL_INT1: G-sensor 中断输出(从机脚, ESP32 不驱动)
                               GPIO_NUM_18,   // ACCEL_INT1: G-sensor 中断输出(从机脚, ESP32 不驱动)
                               GPIO_NUM_21,   // ACCEL_INT1: G-sensor 中断输出(从机脚, ESP32 不驱动)
                               GPIO_NUM_16};  // 总开关
  for (gpio_num_t g : gsPins) {
    LOG_DBG(TAG, "gpio_set_level0,gpio:%d", g);
    gpio_hold_dis(g);                         // 作用: 先解除可能残留的 hold, 否则方向/电平写不进去
    gpio_set_direction(g, GPIO_MODE_OUTPUT);  // 作用: 输出模式 = 主动驱动, 不再高阻
    gpio_set_level(g, 0);                     // 作用: 拉低到 GND, 钳位总线, 杜绝浮空漏电
    gpio_pullup_dis(g);                       // 作用: 关内部上拉(45K), 拉低时上拉会与输出拉低并联耗电
    gpio_pulldown_dis(g);                     // 作用: 关内部下拉(已主动 OUTPUT 0, 内部下拉多余)
    gpio_hold_en(g);                          // 作用: 锁住"输出低"状态(隔离前预锁, isolate 会清, SDK 重锁)
  }
  LOG_INF("PWR", "G-sensor I2C (SDA=3/SCL=2/INT14) pulled LOW for deep sleep");
}

// =====================================================================
// closeUsbPinsForDeepSleep —— 睡前对 USB 数据线 D+/D- 做高阻释放
// 【作用】把 USB_D-(GPIO19=RTC_GPIO19) / USB_D+(GPIO20=RTC_GPIO20) 高阻释放,
//         睡眠期间 ESP32 不驱动 USB 数据线, 消除 RTC 域经数据线向外部漏电的可能。
// 【不影响充电】充电走 VBUS(5V)→充电IC→电池, 与 D+/D- 完全无关;
//               充电状态通过 /STAT(GPIO13) 通知, 也不走数据线。
// 【唤醒自动恢复】唤醒=整片重启, ROM bootloader 上电自动把 GPIO19/20
//               重新配回 USB-Serial-JTAG 模式(芯片出厂内置行为, 不依赖固件代码),
//               USB 烧录/串口日志功能唤醒后即恢复。
// 【入参】无。
// 【返回值】无(void)。
// 【引脚依据】ESP32-S3 datasheet: Pin26=RTC_GPIO19/USB_D-, Pin27=RTC_GPIO20/USB_D+;
//             e39p1 原理图对应 USB 数据线。
// =====================================================================
static void closeUsbPinsForDeepSleep() {
  const gpio_num_t usbPins[] = {GPIO_NUM_18, GPIO_NUM_21};
  for (gpio_num_t g : usbPins) {
    gpio_hold_dis(g);                         // 作用: 先解除可能残留的 hold, 否则方向写不进去
    gpio_set_direction(g, GPIO_MODE_OUTPUT);  // 作用: 输出模式 = 主动驱动, 不再高阻
    gpio_set_level(g, 0);                     // 作用: 拉低到 GND, 钳位总线, 杜绝浮空漏电
    gpio_pullup_dis(g);                       // 作用: 关内部上拉, 睡眠中不留偏置
    gpio_pulldown_dis(g);                     // 作用: 关内部下拉, 睡眠中不留偏置
  }
  LOG_INF("PWR", "USB D+/D- (19/20) released high-Z for deep sleep (charging unaffected)");
}

// =====================================================================
// closeTpSensorI2cForDeepSleep —— 睡前对 TP(触摸) I2C 总线做一次显式"关"操作
// 【作用】把原理图圈中的 TP 组信号(I2C_SDA/SCL/TP_INT#/TP_RST#)在深度睡眠前显式释放:
//           ① TP I2C 两根线(SDA47/SCL48)设纯输入+摘上下拉 = 高阻释放,
//              交给板上外部上拉 R1365/R1366(2.2K)拉到 3.3V = I2C 空闲态(高)。
//              "关总线"= ESP32 侧不再驱动任何电平, 总线上无电流(两端都高阻/高)。
//           ② TP_INT#(18) 本是从机输出脚, ESP32 只保证不驱动(纯输入),
//              电平由从机+上拉决定(无事件时恒高)。
//           ③ TP_RST#(GPIO21) 拉低锁住(触屏进复位态=最彻底的关)不在本函数做——
//              因 esp_sleep_config_gpio_isolate() 会清 RTC 脚的 hold, 该操作移到
//              PowerManager::deepSleepUntilPowerButton() 里 isolate 之后执行(见该文件)。
// 【唤醒影响】深度睡眠唤醒=整片复位, setup() 重新初始化一切; GPIO21 的 hold 由
//             HalGPIO::begin() 开机释放, 恢复与改动前一致的浮空状态(本固件 TP 未启用)。
// 【引脚依据】e39p1 参考工程 Kconfig.projbuild: TP SDA=47/SCL=48/INT=18/RST=21。
// =====================================================================
static void closeTpSensorI2cForDeepSleep() {
  const gpio_num_t pins[] = {GPIO_NUM_47, GPIO_NUM_48,  // TP: I2C_SDA / I2C_SCL
                             GPIO_NUM_18};              // TP_INT#: 触摸中断(从机脚, ESP32 不驱动)
  for (gpio_num_t g : pins) {
    gpio_hold_dis(g);                         // 作用: 先解除可能残留的 hold, 否则方向写不进去
    gpio_set_direction(g, GPIO_MODE_OUTPUT);  // 作用: 输出模式 = 主动驱动, 不再高阻
    gpio_set_level(g, 0);                     // 作用: 拉低到 GND, 钳位总线, 杜绝浮空漏电
    gpio_pullup_dis(g);                       // 作用: 关内部上拉(总线已有外部 2.2K 上拉, 内部 45K 并联无益)
    gpio_pulldown_dis(g);                     // 作用: 关内部下拉(若留下拉会与外部上拉分压, 把线拖到中间电平)
  }
  LOG_INF("PWR", "TP I2C pins released (high-Z, bus idle HIGH via ext. pull-ups)");
}

// =====================================================================
//  enterDeepSleep —— 进入深度睡眠（整机最低功耗）
//  【作用】整备并进入深度睡眠：记录是否从阅读器睡、决定 QuickResume、
//          置 deepSleepInProgress 锁、收尾当前活动、按需保存睡眠帧、
//          收尾当前活动、按需保存睡眠帧、关闭倾角/显示，最后调用 powerManager.startDeepSleep()
//          进入睡眠。深度睡眠是整片复位，唤醒等于重启，函数不返回。
//  【入参】bool fromTimeout（默认 false）：true=因无操作超时触发；
//          false=手动长按电源键触发。影响"超时后是否 QuickResume"。
//  【返回值】无（void）；进入睡眠后不返回。
//  【关键调用】activityManager.goToSleep() 调当前活动 onExit() 收尾；
//             halTiltSensor.deepSleep()/display.deepSleep() 关外设保最后画面；
//             powerManager.startDeepSleep(gpio) 最终睡眠
//             （内部 esp_deep_sleep_start()，不返回）。
// =====================================================================
void enterDeepSleep(bool fromTimeout = false, bool forPowerOff = false) {
  HalPowerManager::Lock powerLock;                                     // 加锁：确保在正常 CPU 频率下准备睡眠
  APP_STATE.lastSleepFromReader = activityManager.isReaderActivity();  // 记下"是否从阅读器睡"
  APP_STATE.resumeActivity = activityManager.currentActivityName();    // 记下"睡前停在哪个活动"

  // 判断是否为 QuickResume 睡眠(熄屏后恢复原帧，而非开机动画)
  // 关机(forPowerOff)不算 QuickResume：下次开机应显示 splash(而非从保存帧快速恢复)。
  // 手动长按电源键休眠(非超时):强制走 QuickResume 唤醒路径,跳过开机动画,
  // 唤醒即用保存的睡眠帧 + 快速刷新恢复上次画面,避免深度睡眠冷启动的 splash 二次刷新拖慢唤醒。
  const bool isQuickResumeSleep =
      !forPowerOff &&
      (fromTimeout == false || SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
       (fromTimeout &&
        SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT));
  APP_STATE.showBootScreen = !isQuickResumeSleep;  // QuickResume 时下次不开机动画

  APP_STATE.saveToFile();  // 持久化运行状态

  // 在活动退出前锁死"正在睡"：否则活动退出时会 silentRestart() 把设备重启而不是睡
  deepSleepInProgress = true;
  LOG_DBG("MAIN", "Entering deep sleep");
  activityManager.goToSleep(fromTimeout, forPowerOff);  // 调用当前活动的 onExit() 等收尾(关机时走 powerOffScreen)

  if (isQuickResumeSleep) {
    saveSleepFrameBuffer();  // 保存当前帧供唤醒恢复
  }

  halTiltSensor.deepSleep();  // 倾角传感器进低功耗
  display.deepSleep();        // 墨水屏进睡眠(保留最后画面)
  // [2026-08-21 深睡漏电修复] 屏收到 0x07 深睡命令后, 把 6 根 EPD 脚浮空(高阻+无上下拉):
  // 屏 IC 马上要被断电(GPIO12 hold LOW), 脚上若残留高电平会经屏 IC 的 ESD 二极管反向灌流漏电。
  floatEpdPinsForDeepSleep();
  // [2026-08-25] TP 与 G-sensor 两条 I2C 总线睡前各自显式"关"(高阻释放);
  // G-sensor 侧拆为独立函数, 语义更清晰(芯片自身随 VBAT 断电 + ESP32 侧高阻);
  // USB D+/D-(RTC 域脚)同样高阻释放——不影响充电(VBUS 独立), 唤醒后 bootloader 自动恢复;
  // TP_RST#(GPIO21) 的复位锁由 PowerManager 在 isolate 之后补做(顺序原因见函数头注释)。
  // [2026-10-09] 关机前确认: 即将拉低 GPIO12(屏供电)与 GPIO16(系统总电源)进入深睡。
  //   GPIO16 由下方 closeGsensorI2cForDeepSleep() 拉低; GPIO12 由 PowerManager::powerDownRailsForSleep() 拉低。
  LOG_INF("PWR", "Powering down: pulling LOW GPIO12(panel=%d) and GPIO16(system=%d) for deep sleep",
          (int)BoardConfig::ACTIVE.display.powerEnable, (int)GPIO_NUM_16);
  closeGsensorI2cForDeepSleep();
  // closeUsbPinsForDeepSleep();
  // closeTpSensorI2cForDeepSleep();

  powerManager.startDeepSleep(
      gpio);  // 原路径: 拆HWCDC+断外设轨+isolate+EXT1+全部拉低+入睡(恢复时取消本行注释、删除下方测试块)
}

// [2026-11-11 空闲全卸载] CJK fallback 结构性缺失钩子(注册见 setupDisplayAndFonts 尾部)。
// 【作用】SD 字体在退出阅读器时被 unloadForIdle() 全量卸载后, 界面动态中文(书名/文件名)
//         首次要绘制时由 GfxRenderer::resolveTextFontId 回调本函数, 从 SD 重新加载字族
//         并重建 UI fallback 表。固定中文 UI 文案走 flash 烘焙字体, 不会走到这里。
// 【线程】渲染/测量路径内被调用(调用方持 RenderLock), 与 TextSettingsActivity applyFamily
//         的持锁 ensureLoaded 同级串行。ensureLoaded 已加载时早退, 重复触发零成本。
static void reloadSdFontOnCjkMiss() {
  sdFontSystem.ensureLoaded(renderer);
}

// =====================================================================
//  setupDisplayAndFonts —— 初始化显示硬件 + 注册全部字体
//  【作用】依次初始化墨水屏控制器、渲染器、活动栈；初始化字体解压器
//          并把各字号 FontFamily 注册进渲染器；最后扫描加载 SD 卡字体。
//  【入参】bool seamless（默认 false）：true=无缝初始化（不清屏，避免闪屏）。
//  【返回值】无（void）。
//  【关键调用】display.begin() 初始化屏控制器；renderer.begin() 分配帧缓冲；
//             renderer.insertFont() 注册字体；sdFontSystem.begin() 加载 SD 字体。
// =====================================================================
void setupDisplayAndFonts(bool seamless = false) {
  // [BPWR 2026-11-06] P2 诊断打点: 显示初始化门口的 VBAT —— 与 P1 对照看电压是否已被拉低。
  Serial.printf("[BPWR] t=%lums vbat=%dmV chg=%d P2-enterSetupDisplay\n", (unsigned long)millis(),
                powerManager.getBatteryMillivolts(), (int)analogReadMilliVolts(13));
  display.begin(seamless);  // 作用: 初始化墨水屏控制器（seamless 时不清屏，避免闪屏）
  // [2026-09-16 TWDT 修复] 装"长 BUSY 等待喂狗"钩子: 覆盖【所有】 displayBuffer / displayGrayscaleBase
  //   最终经 EpdBus::waitBusy 的同步刷新阻塞(SSD1680 约 0.4~0.9s, 上限 30s; 该等待内部只 delay(1) 不喂狗)。
  //   一次 loop() 内"解码+渲染+刷新"叠加超过 5s TWDT 即 panic 重启 —— 首次打开大封面 EPUB 即触发此路径。
  //   钩子每等到阈值(>20ms)就 resetTaskWatchdogIfSubscribed() 喂一次狗, 化解整类问题; 返回 false 表示
  //   "我没替你睡", 回落普通 delay(1), 故【不改变任何刷新时序】, 只多喂狗。零改 SDK、零逐点改。
  display.setBusyWaitSliceHook([](int8_t, uint8_t) {
    resetTaskWatchdogIfSubscribed();  // 长 BUSY 等待期间持续喂 TWDT, 防 loop() 阻塞 >5s panic
    return false;                     // 不改刷新时序, 回落普通 delay(1)
  });
  renderer.begin();                               // 初始化渲染器(分配帧缓冲等)
  GfxRenderer::setPanelPushHook(onPanelPush);     // [PWR-SAVE] 注册推屏钩子(每次推屏续期空闲计时)
  activityManager.setPreRenderHook(onPreRender);  // [PWR-SAVE] 注册预渲染钩子(绘制前先上电)
  // [2026-10-26] 注册低电量弹窗 overlay: renderTaskLoop 在 currentActivity 渲染后调用,
  //   仅当 g_lowBatteryPopupVisible 为真才绘制(覆盖所有界面), 否则零开销跳过。
  activityManager.setOverlayDrawHook([](GfxRenderer& r) {
    if (!g_lowBatteryPopupVisible) return;
    GUI.drawLowBatteryPopup(r, tr(STR_BATTERY_LOW), tr(STR_BATTERY_LOW_HINT));
    r.displayBuffer();
  });
  activityManager.begin();                        // 初始化活动栈
  LOG_DBG("MAIN", "Display initialized");

  // 初始化字体解压器(读者字体是压缩的)
  if (!fontDecompressor.init()) {
    LOG_ERR("MAIN", "Font decompressor init failed");  // 失败仅记录，不致命
  }
  fontCacheManager.setFontDecompressor(&fontDecompressor);  // 让字体缓存能解压
  renderer.setFontCacheManager(&fontCacheManager);          // 渲染器用字体缓存

  // 注册各字号字体(传入 fontId 常量 + 对应 Family)
  renderer.insertFont(NOTOSERIF_14_FONT_ID, notoserif14FontFamily);
#ifndef OMIT_FONTS
  renderer.insertFont(NOTOSERIF_12_FONT_ID, notoserif12FontFamily);
  renderer.insertFont(NOTOSERIF_16_FONT_ID, notoserif16FontFamily);
  renderer.insertFont(NOTOSERIF_18_FONT_ID, notoserif18FontFamily);

  renderer.insertFont(NOTOSANS_12_FONT_ID, notosans12FontFamily);
  renderer.insertFont(NOTOSANS_14_FONT_ID, notosans14FontFamily);
  renderer.insertFont(NOTOSANS_16_FONT_ID, notosans16FontFamily);
  renderer.insertFont(NOTOSANS_18_FONT_ID, notosans18FontFamily);
#endif  // OMIT_FONTS
  renderer.insertFont(UI_12_FONT_ID, ui12FontFamily);
  renderer.insertFont(UI_10_DIGITS_FONT_ID, ui10DigitsFontFamily);  // [2026-11-23] 电量百分比/阅读页页码 10pt

#ifdef CROSSPOINT_CJK_FLASH_FONT
  // [2026-09-10] Flash-resident CJK UI 字体(由 tools/bake_ui_cjk.py 生成):
  //   [2026-10-26] 日文移除后只烘 SC 一个字体, 含 chinese.yaml 全部中文字形
  //   (及串内出现的 ASCII; 现 SC 头文件仍是历史"中日并集"烘焙版, 含约 20KB
  //   假名等冗余字形, 重跑 bake 可再省), 14pt 单尺寸, 约 170KB rodata,
  //   让 UI 即使没插 SD 卡也能显示中文。
  //   启用方法: 跑 tools/bake_ui_cjk.py → 生成 .h → 在 platformio.ini 的 build_flags
  //   加 -DCROSSPOINT_CJK_FLASH_FONT → 重新编。
  // CJK EpdFont/EpdFontFamily 对象声明在文件全局作用域(见上方字体注册段),
  // 必须如此: 若放在本函数内为局部变量, setupDisplayAndFonts() 返回后即被销毁,
  // insertFont 按值拷贝的 family 内 regular/bold 指针将悬垂 → 渲染 CJK 时 use-after-free 崩溃。
#if defined(CROSSPOINT_ENABLE_JA)
  // [2026-12-02] jan env 额外注册: JA ID(本构建 flashCjk14 三元式用它)与 JP 字体。
  //   注意 SC 家族的数据源由上方 include 门控决定: jan env 编入的是含假名并集版
  //   (notosanssc_ui_14_ja_*.h, 符号名相同), 故下方无条件注册的 SC_ID 在 jan env
  //   拿到的就是 ja 版数据 —— 与本函数原注释"jan env SC/SC_JA 两 ID 注册同一 family"一致。
  renderer.insertFont(NOTOSANSSC_UI_14_JA_FONT_ID, notosanssc_ui_14_family);
  renderer.insertFont(NOTOSANSJP_UI_14_FONT_ID, notosansjp_ui_14_family);
#endif  // CROSSPOINT_ENABLE_JA
  // [2026-12-02 修复·真机回归] SC 字体注册必须【无条件】执行(HEAD :1081 原语义):
  //   日文版工作曾把本行挪进 CROSSPOINT_ENABLE_JA 块, 导致非 jan env(如 e39p1)不再注册
  //   NOTOSANSSC_UI_14_FONT_ID -> flashCjk14 指向 fontMap 里不存在的键 -> resolveTextFontId
  //   reroute 后 find 失败原样返回拉丁主字体 -> 全部中文变 tofu、ASCII 正常
  //   (2026-12-02 真机 CloudDownload 页实测: "PDF下载.epub" 的 CJK 全豆腐)。
  //   非 jan env 本行注册纯中文版(3695 字); jan env 注册含假名并集版(include 门控)。
  renderer.insertFont(NOTOSANSSC_UI_14_FONT_ID, notosanssc_ui_14_family);
  // 按当前用户语言选语种, 注册到【所有】非 CJK UI 字号 —— 复用同一个 14pt 字体,
  // CJK 段统一以 14pt 渲染(比大标题略小, 但绝不会出现缺字方框)。这一步必须在
  // sdFontSystem.begin() 之前完成: [2026-10-28 两级整串择优] resolveTextFontId 内置
  // flash 候选①(整串全覆盖优先), 本表登记的条目在 SD 字体加载后被 setupUiFallbacks
  // 覆盖为候选②(SD) —— 只有 flash 盖不全的串(书名/作者等动态内容)才整串走 SD;
  // 无 SD 时本表条目就是唯一回退, 继续生效。绝不 per-glyph 混字体(方案A 教训)。
  // 【不变量: 语言可运行中切换, 但字体只在开机选定】2026-09-11 修 bug: 设置→语言
  //   (LanguageSelectActivity::handleSelection) 只写 SETTINGS.language + saveToFile 后
  //   立即 onBack(), **不重启**, 而 flashCjk14 只在开机时算一次 → 中文开机再切语言时,
  //   回退仍指向 SC 字体。为保证此时不缺字, tools/bake_ui_cjk.py 把【两种语言的
  //   字符并集(UNION)】同时烘进 SC/JP 两个字体 → 无论本行选中谁, 各语言 UI 文案都能画全。
  //   所以本行只决定"汉字字形形态", 不决定"有没有字形"。
  //   [2026-10-26] 日文已移除, 语言只剩 EN/ZH → CJK 烘焙字体恒为 SC 一枚,
  //   原 (lang==JP) ? JP字体 : SC字体 三元式删除。
  //   [2026-12-02] e39p1_jan 恢复三元式 + 双 SC 产物分流: jan env 的 SC 槽用
  //   NOTOSANSSC_UI_14_JA_FONT_ID(含假名并集版, 运行中切语言不缺字不变量维持);
  //   非 jan env 无 CROSSPOINT_ENABLE_JA, 恒走纯中文版 SC 分支与 1.3.6 完全一致。
#if defined(CROSSPOINT_ENABLE_JA)
  const int flashCjk14 =
      (SETTINGS.language == static_cast<uint8_t>(Language::JP)) ? NOTOSANSJP_UI_14_FONT_ID : NOTOSANSSC_UI_14_JA_FONT_ID;
#else
  const int flashCjk14 = NOTOSANSSC_UI_14_FONT_ID;
#endif  // CROSSPOINT_ENABLE_JA
  // 【为什么用数组而不是逐行 setFallbackFont】2026-09-11 修 bug: 之前逐行手写时漏登记了
  //   NOTOSERIF_14_FONT_ID, 于是凡是用该字号 + tr() 绘制的 CJK 文案(如 PhonePushActivity
  //   中间那行"正在获取列表"/错误提示)取不到字形, getGlyph() 落到 REPLACEMENT_GLYPH
  //   (0xFFFD, 见 lib/Utf8/Utf8.h:5), 屏幕上就是一个"黑菱形中间问号"的替换框。
  //   改为数组后新增字号只需在此表登记一行, 不会再漏。
  // 【改 UI 时必须同步校验】本表必须覆盖 fontIds.h 里【每一个】会用 tr() 文案绘字的字号;
  //   未登记的字号在 resolveTextFontId 会因查不到回退条目而原样返回主字体
  //   (见 lib/GfxRenderer/GfxRenderer.cpp:210-213) → 该字号下的 CJK 全部变替换框。
  static const int kCjkFallbackHostFontIds[] = {
      UI_12_FONT_ID,        NOTOSANS_12_FONT_ID,
      NOTOSANS_14_FONT_ID,  NOTOSANS_16_FONT_ID,  NOTOSANS_18_FONT_ID, NOTOSERIF_12_FONT_ID,
      NOTOSERIF_14_FONT_ID,  // ← 2026-09-11 补: 此前漏登记, 导致 PhonePush 中间提示词变替换框
      NOTOSERIF_16_FONT_ID, NOTOSERIF_18_FONT_ID,
  };
  for (const int hostFontId : kCjkFallbackHostFontIds) {
    // 作用: setFallbackFont(primaryFontId, fallbackFontId) -> void, 把 primaryFontId 登记为
    //   "画不了 CJK 时改走 fallbackFontId"(存进 fallbackFontMap_, 见 GfxRenderer.h:151)。
    //   对未 insertFont 的字号(如 OMIT_FONTS 分支)登记也无害: resolveTextFontId 内部
    //   fontMap.find 失败即原样返回主字体, 不会崩。
    renderer.setFallbackFont(hostFontId, flashCjk14);
  }
  // 让 CJK 烘焙字体(flashCjk14)在缺 ASCII/数字/标点时回退到 14pt 拉丁字体(NOTOSANS_14),
  // 这样"我的书.epub"这类中文文件名里的扩展名/标点能正常画出, 而不是变成方块。
  // 选 14pt 拉丁字体与 flashCjk14 同字号, 整串仍保持 14pt(CJK 段统一 14pt 的不变量不变)。
  // 由 EpdFontFamily 的 per-glyph 回退实现: 渲染时每个字形优先用主字体, 主字体没有再试回退字体,
  // 且调用方会用真正提供字形的 family 的 fontData 取位图, 跨字体不会取错数据。
  renderer.setFontFallback(flashCjk14, NOTOSANS_14_FONT_ID);
  // [2026-11-30 扩容核验] 日志带出烘焙字库的区间数(2509 = 3695 字扩容版; 旧 778 字版只有 ~470),
  //   启动日志一眼即可确认刷进的是哪一版烘焙集(bake_ui_cjk.py 每次重烘都会变)。
  LOG_DBG("MAIN", "CJK flash UI font registered (lang=%u, intervals=%u)",
          SETTINGS.language, notosanssc_ui_14_w400.intervalCount);
#endif  // CROSSPOINT_CJK_FLASH_FONT

#ifndef E39P1_NO_SD
  // 作用: sdFontSystem.begin(renderer) -> void —— 扫描 SD 卡上的自定义字体并加载。
  //   [2026-10-09] 本调用点在 boot 期, 而 SD 挂载被推迟到 HomeActivity 后台轮询, 故此时
  //   Storage.ready() 通常为假 → begin() 内部会跳过 registry_.discover()(只登记 resolver + 保留
  //   用户已存的 sdFontFamilyName 不清), 真正的扫描由 HomeActivity.cpp:137 挂载成功后那次完成。
  //   (少数板型在 boot 就挂上了卡, 则本次即完成扫描, 后续那次是幂等重扫。)
  sdFontSystem.begin(renderer);
  // [2026-11-11 空闲全卸载] 注册 CJK fallback 结构性缺失钩子: SD 字体被 unloadForIdle
  //   卸载后, 动态中文(书名/文件名)首次绘制时由此惰性重载(详见 reloadSdFontOnCjkMiss)。
  renderer.setCjkFallbackMissHook(reloadSdFontOnCjkMiss);
#endif

  LOG_DBG("MAIN", "Fonts setup");
}

// =====================================================================
//  setup —— Arduino 入口，上电后执行一次
//  【作用】完成上电初始化与首屏路由：锁存电源→串口→系统/HAL 初始化→
//          SD 卡→读取设置/状态→判断唤醒原因→显示/字体初始化→按
//          BootResume 决定首屏（主页/阅读器/崩溃页/恢复刷机）→等待电源键松开。
//  【入参】无
//  【返回值】无（void）。
//  【关键调用】BoardConfig::holdPowerRails() 锁电源轨；Storage.begin() 挂 SD；
//             SETTINGS/APP_STATE/RECENT_BOOKS 等 loadFromFile() 读持久化；
//             activityManager.goHome()/goToReader() 路由；enterDeepSleep() 睡眠。
// =====================================================================

void setup() {
  LOG_INF("MAIN", "setup");
  // [2026-11-06 诊断 v2] gpio12down 标记: 确认本次构建把 GPIO12 钳低(面板电源轨强制断电) + 实际电平。
  //   带宏(e39p1_uart0 诊断构建)打 "gpio12down"; 不带宏的正常构建打 "gpio12up", 互相对照。
  //   作用: digitalRead(GPIO_NUM_12)=读屏供电使能脚实际电平(0=面板断电, 1=面板供电)。
#if BOOTPWR_FORCE_GPIO12_LOW
  LOG_INF("BPWR", "gpio12down (BOOTPWR_FORCE_GPIO12_LOW) t=%lums gpio12=%d",
          (unsigned long)millis(), (int)digitalRead(GPIO_NUM_12));
#else
  LOG_INF("BPWR", "gpio12up (normal build) t=%lums gpio12=%d",
          (unsigned long)millis(), (int)digitalRead(GPIO_NUM_12));
#endif
  BoardConfig::holdPowerRails();  // 作用: 锁存电源轨(VSYS 保持)，防止按键松开后系统掉电(setup 时已上电, 直接拉高 GPIO16 自保持)

  t1 = millis();  // 记录启动时刻

  // [2026-10-30 静默重启加速] 提前读取静默重启标志: RTC_NOINIT 变量随时可读, 供下方跳过 250ms 串口等待。
  const bool isSilentReboot = (silentRebootMagic == SILENT_REBOOT_MAGIC);

#ifdef ENABLE_SERIAL_LOG
  // 串口最早初始化：冷启动 begin() 前延时 250ms 等 USB 枚举; 静默重启不要串口日志, 直接跳过省 ~250ms
  if (!isSilentReboot) delay(250);
  Serial.begin(115200);
#if LOG_SERIAL_HAS_TX_TIMEOUT
  logSetTxTimeoutMs(1);  // 这个 1ms 超时是关键，别改
#endif
#if FREEINK_DEVICE_E39P1 || FREEINK_DEVICE_E39P1_42
  // [2026-09-30 验证] holdPowerRails() 已在 main.cpp:814 把 GPIO16 拉 HIGH(系统总电源自保持);
  // 此处串口已 begin, 读回电平确认电源轨确实上电。e39p1 / e39p1_cn(同 E39P1 profile) / e39p1_42 三 env 共用本文件, 均生效。
  LOG_INF("MAIN", "GPIO16 after holdPowerRails=%d", (int)digitalRead(GPIO_NUM_16));
  // [BPWR 2026-11-06] P1 诊断打点: 开机 VBAT 基线 —— 验证"低电量+面板浪涌→POWERON 循环"假设的前提。
  //   作用: getBatteryMillivolts()=单次 ADC 采电池电压(mV, ~0.1ms, HalPowerManager.cpp:142);
  //         analogReadMilliVolts(13)=充电状态脚(/STAT)原始电压, >0=有充电电压。
  //   成本: 每次开机仅 1 行(~4ms 串口线上时间) + 1 次 ADC 采样, 一次性, 对启动时序无可测影响。
  Serial.printf("[BPWR] t=%lums vbat=%dmV chg=%d P1-postHoldRails\n", (unsigned long)millis(),
                powerManager.getBatteryMillivolts(), (int)analogReadMilliVolts(13));
#endif
#endif

  // 【2026-11-02 U 盘调试】启动早期 dump RTC 日志环(getLastLogs)：U 盘模式期间 CDC 与 MSC 同属
  //   TinyUSB 设备栈, 打开 U 盘后串口常被占用/断开, 崩溃前的 LOG_* 只能靠 RTC 环(跨软重启保留, 掉电清零)
  //   留存。重启后 CDC 一连上就把上次最后 16 行打印出来, 方便从 pio device monitor 抓"退出闪退/不识别"现场。
  //   HAL_SYSTEM begin 之前 logSerial 已就绪(上方 #if ENABLE_SERIAL_LOG 段), 此处可直接打。
  {
    const std::string lastBootLogs = getLastLogs();
    if (!lastBootLogs.empty()) {
      LOG_INF("MAIN", "--- last logs before reboot (U-disk debug) ---\n%s", lastBootLogs.c_str());
    }
  }

  HalSystem::begin();

  // [2026-08-25 TLS 后端切回 mbedTLS] 原先的 wolfSSL + 48KB 开机预留"握手竞技场"会挤掉 Wi-Fi 初始化
  //   所需的连续缓冲(esp_wifi_init 返回 0x101 = ESP_ERR_NO_MEM)。现改用 ESP-IDF 自带的 mbedTLS 作 TLS
  //   后端(SecureClient.cpp 通过自定义 BIO 接入 WiFiClient 传输层), TLS 会话状态按连接从全局堆分配(
  //   不再预留整块), 故开机不再抠走大块内存、esp_wifi_init 不再饿死。代价: 预编译 mbedTLS 的 TLS 1.3
  //   为空桩 → 仅 TLS-1.3 的 KOSync 同步服务器握手失败 -0x7780(书签/进度同步断), 这是切换时已知的回退。
  //   mbedTLS 的链接依赖已在 platformio.ini 通过 -DFREEINK_NET_WOLFSSL=1 开启(此宏现仅作"TLS 传输已编译
  //   进固件"的总开关, 不再表示 wolfSSL)。

  // 【2026-10-27 改按需懒建】TaskWorker 不再开机建线程: 8KB 栈 + 常驻 pthread 改为首次 submit()
  //   网络任务时才由 TaskWorker::submit() 内部懒分配(见 TaskWorker.cpp)。开机堆本就紧张, 这 8KB 在
  //   只读/首屏阶段完全用不到, 推迟到真正联网(配网/进度上报/下载)时再申请更划算。深睡 resume 后
  //   DRAM 清空导致 s_started_ 复位, 首帧 submit 会自动重建, 无需此处预热。

  // ---------------------------------------------------------------------
  // 【修复 2026-08-07】预装 GPIO 中断服务，规避 ipc1 任务栈溢出导致的开机随机重启
  //
  // 现象: 开机到首次刷屏(EpdBus 给 BUSY 脚 attachInterrupt)时随机 panic：
  //       "Stack canary watchpoint triggered (ipc1)"
  //       backtrace: ipc_task → gpio_isr_register_on_core_static → esp_intr_alloc
  //                  → heap_caps_malloc → (被中断打断) _frxt_int_enter → _xt_context_save
  //
  // 根因: Arduino attachInterrupt() 首次调用会走 gpio_install_isr_service()，
  //       而 IDF 的 gpio_isr_register() 一律用 esp_ipc_call_blocking() 把中断分配
  //       派发到目标核的 ipc 任务上执行。预编译框架里 CONFIG_ESP_IPC_TASK_STACK_SIZE=1024，
  //       ipc1 只有 1KB 栈；esp_intr_alloc→heap_caps_malloc 这条链本身就吃掉大半，
  //       此时若有中断插进来做上下文保存(_xt_context_save 约 256B)
  //
  // 对策: 在 setup 最早期(后台任务尚未建立、core1 最安静时)主动装一次 ISR 服务。
  //       之后 EpdBus 的 attachInterrupt() 里 gpio_install_isr_service() 会返回
  //       ESP_ERR_INVALID_STATE，Arduino 视作"已初始化"，只走 gpio_isr_handler_add()——
  //       这条路径不再经过 ipc 任务，也就不存在 1KB 栈被打穿的问题。
  //
  // 入参 0: 中断分配标志。必须与 Arduino 内部使用的 ARDUINO_ISR_FLAG 一致，
  //         本框架 CONFIG_ARDUINO_ISR_IRAM 未开启 → ARDUINO_ISR_FLAG == 0。
  // 返回值: ESP_OK 首次安装成功；ESP_ERR_INVALID_STATE 已装过(重复调用，无害)。
  {
    const esp_err_t isrSvc = gpio_install_isr_service(0);
    LOG_INF("MAIN", "gpio_install_isr_service early: %s", esp_err_to_name(isrSvc));
  }

  // 静默重启标志已在 setup 顶部提前读出(isSilentReboot); 此处仅"读-改-清"防后续 panic 误入静默重启循环,
  // 并限定 target 范围: 冷启动时 RTC_NOINIT 是未初始化随机值, 必须夹到合法范围。
  const uint32_t snapshotTarget = (isSilentReboot && silentRebootTarget <= SILENT_REBOOT_TARGET_PHONE_TRANSFER)
                                      ? silentRebootTarget
                                      : 0;  // 合法目标
  silentRebootMagic = 0;                    // 清除魔数
  silentRebootTarget = 0;                   // 清除目标

  gpio.begin();               // GPIO 初始化
#ifdef ENABLE_E39P1_TOUCH
  // e39p1_touch 分支: 初始化 Hynitron CST826 触摸(I2C bus1 + INT18 + RST21)。
  //   必须放在 gpio.begin() 之后 —— IRQ 脚的 GPIO 中断服务已在上面 setup 早期
  //   (gpio_install_isr_service, main.cpp:1001)统一安装, 驱动只 add handler 不重装。
  //   仅 touch build 编译/链接, 其它 env 不引用、不链入。
  //   [2026-11-05] TP 供电时序修复(先拉高屏电源轨 GPIO12 = TP VDD, 再 RST 脉冲)在
  //   桥接层 e39p1TouchInit() 内部完成 —— 触摸硬件知识归触摸层, main.cpp 不碰引脚。
  e39p1TouchInit();
#endif
  powerManager.begin();       // 电源管理初始化
  halTiltSensor.begin();      // 倾角传感器初始化
  halShakeSensor.begin();     // 晃动翻页初始化(仅判定本板是否支持, 不碰 I2C)
  halShakeSensor.powerOff();  // 显式给加速度计断电(满足"setup 先断电")
  halClock.begin();           // 时钟初始化
#ifdef E39P1_NO_SD
  // [PSRAM 实验 2026-08-31] e39p1_psram 专用(-DE39P1_NO_SD): OPI PSRAM 独占 GPIO33-37,
  // 与 SDMMC 五线(d2/d3/cmd/clk/d0)硬冲突 → SDMMC host 一初始化即死总线(send_op_cond 0x107
  // 超时), SD 类 store 若去读死总线无喂狗 → TG1WDT 复位循环。
  // 故: ① 完全不调 Storage.begin()(SDMMC host 不初始化, 不碰 GPIO33-37);
  //     ② 跳过 checkPanic/ensureDirectoryExists/SD 类 store 的 loadFromFile(APP_STATE/RECENT_BOOKS/
  //        KOREADER/OPDS 走 SD 路径且无 ready() 前置检查, 会撞死总线; 未加载即用成员初始化器的代码默认值);
  //     ③ Storage.ready() 恒 false, 运行期 SD 入口由 Activity::requireSdCard() 守卫挡住。
  //     ④ 【2026-09-01】用户设置 CrossPointSettings 已迁 NVS(kPersistToNvs=true), 与 SD 无关,
  //        故在 #endif 之后仍调 SETTINGS.loadFromFile() 从 NVS 回读(见下方)。
  // 【作用】ESP.getPsramSize()/getFreePsram()/getFreeHeap()(Arduino.h) —— 打印 PSRAM 是否
  //         真正映射成功(>0 才算 CONFIG_SPIRAM 生效), 这是本实验要验证的核心指标。
  LOG_INF("MAIN", "E39P1_NO_SD: SD skipped (GPIO33-37 PSRAM conflict), storageSts=0");
  LOG_INF("MAIN", "PSRAM check: size=%u bytes, free=%u bytes, free heap=%u bytes",
          static_cast<unsigned>(ESP.getPsramSize()), static_cast<unsigned>(ESP.getFreePsram()),
          static_cast<unsigned>(ESP.getFreeHeap()));
#else
  // [2026-10-09] 开机不再探 SD: 实测 e39p1 卡上电后需 ~187s 才应答 ACMD41, 开机 1 轮探卡必失败
  // (0x107/0x108), 纯属白等且刷屏错误日志。改为完全交给 HomeActivity::pollSdCardInBackground()
  // (每 500ms 一次、最多 5 次) 与 Activity::requireSdCard()(用户点 SD 入口按需挂载) 后台补挂 ——
  // 卡真正就绪后 ~50ms 即可挂上。SD 后端 store(APP_STATE/RECENT_BOOKS/KOREADER/OPDS) 经下方
  // sdReadyAtBoot 守卫自动 defer, 不崩、不丢数据(仅本次开机暂不加载, 由补挂点补读)。
  // 注: 原本紧跟其后的 HalSystem::checkPanic()(往 SD 写 crash_report.txt) 与
  //     ensureDirectoryExists("/.aireader")(!initialized 时直接 return false) 一并跳过 —— 二者皆依赖 Storage.begin()。
  LOG_INF("MAIN", "SD mount deferred to HomeActivity background poll (boot does not probe SD)");

#endif
  // 【2026-09-01 修复】用户设置(CrossPointSettings)已持久化到 NVS, 与 SD 卡相互独立,
  //   故即使在 E39P1_NO_SD 模式下也必须回读, 否则内存里 powerOffTimeoutMinutes 等字段会停在
  //   C++ 默认值(5 分钟), 表现为"设置成 0/其它值, 重刷或重启后又变回 5 分钟"。
  //   NVS 回读走 Preferences(与 NvsStore::instance().begin() 是两套独立机制), 不依赖 Storage.begin(), NO_SD 下安全。
  SETTINGS.loadFromFile();  // 用户设置: 始终从 NVS 回读(与 SD 无关)
  // power-off timer 取值来源:
  //   [POWCHECK] 配了 -DPOWCHECK=1(platformio.ini [env:e39p1]) → 固定 1 分钟, 忽略下方 NVS 值;
  //   未配 → 读 NVS/设置页(0=Never 禁用, 无存档用代码默认 5 分钟)。
#ifdef POWCHECK
  LOG_INF("PWR", "Power-off timer = 1 min (FIXED via POWCHECK; NVS=%u ignored)", SETTINGS.powerOffTimeoutMinutes);
#else
  LOG_INF("PWR", "Power-off timer = %u min (source: %s)", SETTINGS.powerOffTimeoutMinutes,
          SETTINGS.powerOffTimeoutFromNvs ? "NVS" : "default");
#endif
#ifndef E39P1_NO_SD
  // [2026-10-08 SD 未就绪不阻塞开机] 这两份(以及下方 KOREADER/OPDS)都走 SD 文件后端
  //   (kPersistToNvs=false)。开机那一刻卡没应答 ACMD41(0x107)时 Storage.ready()==false,
  //   此时 readDocFromFile() 里 Storage.exists() 必返 false → loadFromFile() 直接 return false,
  //   不报错也不加载 —— 于是"开机这次"的内存里 recentBooks/APP_STATE 是空的。
  //   显式判 ready() 的目的不是防崩(它本来也不会崩), 而是:
  //     ① 打一条明确日志, 以后看串口就知道"这次开机没读到"而不是"记录丢了";
  //     ② 把这次"漏读"的责任交给后面的补读点:
  //        - Activity::requireSdCard()(Activity.cpp) 在用户点进任一 SD 入口补挂成功后补读;
  //        - HomeActivity::loop() 的后台轮询(500ms×5 次)挂上后补读并刷新首页。
  //   作用: HalStorage::ready() const -> bool, 只是读 SDCardManager 的 initialized 标志, 不碰硬件。
  const bool sdReadyAtBoot = Storage.ready();
  if (sdReadyAtBoot) {
    APP_STATE.loadFromFile();     // 应用运行状态
    RECENT_BOOKS.loadFromFile();  // 最近阅读
  } else {
    LOG_INF("MAIN", "SD not ready at boot; defer APP_STATE/recent load to on-demand mount");
  }
#endif
  // [2026-09-10] 启动时按 SETTINGS.language 恢复用户上次选择的语言, 但只采信
  //   LanguageSelectActivity 暴露的选项: EN / ZH(2026-12-02 起 jan env 另加 JP)。
  //   其余语言的字段值仍保留在 NVS(存档兼容), 但启动时不被采信, 落到 EN ——
  //   避免老用户被锁在外语上又没入口可改。
  //   [2026-10-26] JP=32 已从枚举删除; 老 NVS 若存了 32(旧日文), 会自然落到 EN,
  //   用户可在 设置→语言 里重选。
  //   SETTINGS.language 字段含义: Language 枚举值, 默认 0 = EN (见 CrossPointSettings.h:290)。
  //   [2026-11-16] 语言精简为 EN/ZH 后 Language::ZH = 1 (原为 31, 见 I18nKeys.h)。
  //   [2026-12-02] e39p1_jan 恢复日文后 Language::JP = 2 (枚举由 gen_i18n.py 重生成)。
  //   采信条件与 LanguageSelectActivity 的选项列表严格同源: CROSSPOINT_ENABLE_JA
  //   在 → kSupportedLangs 里有 JP → 这里同样放行 JP, 否则 e39p1_jan 默认日语会被
  //   本闸门拒掉落到英文(默认值 2 不在旧白名单里)。非 jan env 不定义宏, 行为不变;
  //   老 NVS 若存过 32(旧枚举值), 与现在的 2 不同值, 仍会安全落到 EN。
  {
    const uint8_t saved = SETTINGS.language;
    Language bootLang = Language::EN;
    bool trusted = (saved == static_cast<uint8_t>(Language::ZH)) ||
                   (saved == static_cast<uint8_t>(Language::EN));
#if defined(CROSSPOINT_ENABLE_JA)
    trusted = trusted || (saved == static_cast<uint8_t>(Language::JP));
#endif  // CROSSPOINT_ENABLE_JA
    if (trusted) {
      bootLang = static_cast<Language>(saved);
    }
    I18N.setLanguage(bootLang);
  }
#ifndef E39P1_NO_SD
  // 同上: 这两份也是 SD 后端, 开机未挂载时读了也是空转, 等补挂点触发时再一起补读。
  if (sdReadyAtBoot) {
    KOREADER_STORE.loadFromFile();  // KOReader 凭据
    OPDS_STORE.loadFromFile();      // OPDS 服务器列表
  }
#endif
  UITheme::getInstance().reload();                             // 重新加载主题
  ButtonNavigator::setMappedInputManager(mappedInputManager);  // 给按钮导航器设输入管理

  // 初始化 NVS(开机密码 / 关机画面按用户要求持久化于此)。
  // 【作用】NvsStore::begin() —— 打开默认 nvs 分区命名空间 crosspt；失败仅降级, 不影响其余启动。
  NvsStore::instance().begin();
  // 【作用】若 NVS 中已存"关机画面"选择, 载入到 SETTINGS.powerOffScreen(供 SleepActivity 渲染)。
  //        开机密码不进内存, 仅在 BootLockActivity 需要时读 NVS。
  if (NvsStore::instance().hasPowerOffScreen()) {
    SETTINGS.powerOffScreen = NvsStore::instance().getPowerOffScreen();
  }
  // 【作用】若 NVS 中已存"显示按键标签"开关, 载入到 SETTINGS.showButtonLabels(供 BaseTheme::drawButtonHints
  //        渲染期实时读取, 控制是否绘制底部/侧边物理按键提示条)。无 SD 卡时该项仍生效。
  if (NvsStore::instance().hasShowButtonLabels()) {
    SETTINGS.showButtonLabels = NvsStore::instance().getShowButtonLabels();
  }
  // 【作用】若 NVS 中已存"阅读进度上传"开关, 载入到 SETTINGS.uploadBookProgress(供 ReadProgressReporter
  //        退书上报时读取)。无记录/无 NVS 时保持代码默认值 0=关闭(用户 2026-10-26 拍板)。
  if (NvsStore::instance().hasUploadBookProgress()) {
    SETTINGS.uploadBookProgress = NvsStore::instance().getUploadBookProgress();
  }
  // [2026-09-14 续开记录卫生] 静默重启续开记录(NvsStore reopnT/reopnP)只在 Silent 重启的【当次】有效;
  //   非 Silent 启动(冷启动/深睡唤醒)说明上次写入后设备掉电或正常睡醒, 记录已过期 —— 此处清掉,
  //   防止未来某次无关的 silentRestart(target=home) 误把它当成"要续开文件"而劫持开机路由。
  //   作用: getReopenType() -> uint8_t(0=无记录, 1=续开文件); clearReopen() -> 删除 reopnT/reopnP 两键。
  if (!isSilentReboot && NvsStore::instance().getReopenType() != 0) {
    LOG_INF("MAIN", "stale reopen record found on non-silent boot, clearing");
    NvsStore::instance().clearReopen();
  }
  // [2026-10-16 首页选中卫生] 首页选中项记忆(NVS "homesel")与续开记录同理, 只在 Silent 重启的
  //   【当次】恢复有意义(如 PhonePush 退出低堆重启后仍选中 Cloud)。非 Silent 启动(关机再开机/
  //   深睡唤醒)一律清回 0(Book), 保证"开机默认选中 Book", 与 Portrait 时行为一致 —— 不受上次
  //   是否进过 Settings / 是否翻转过方向影响。Silent 重启路径不清, 保留 2026-10-14 的恢复能力。
  //   作用: resetPersistedSelection() -> 静态 lastSelectorIndex=0 + NVS "homesel" 写 0(Book)。
  if (!isSilentReboot && NvsStore::instance().getHomeSelectedIndex() != 0) {
    LOG_INF("MAIN", "non-silent boot: reset home selection to Book (was %d)",
            NvsStore::instance().getHomeSelectedIndex());
    HomeActivity::resetPersistedSelection();
  }

  // 判断唤醒原因
  const auto wakeupReason = gpio.getWakeupReason();  // 返回 PowerButton/AfterUSBPower/AfterFlash/Other
  // [诊断 2026-08-04] 唤醒路径: 打印唤醒原因 + 进入校验时已过去的 boot 毫秒数(用于判断"用户已松手/未达长按")。
  LOG_DBG("MAIN", "wakeupReason=%d bootMsAtVerify=%lu", static_cast<int>(wakeupReason), millis());
  // [诊断 2026-08-04] 唤醒瞬间读取电源脚电平: 若 wakeupReason=PowerButton 但此时 pin 已释放(HIGH),
  // 说明是"之前那次按下"触发的唤醒(唤醒后到采样已松手); 若仍为 LOW, 说明唤醒时按键确实按住 → 真实按键唤醒。
  {
    const int pwrPin = BoardConfig::ACTIVE.input.power;
    LOG_DBG("MAIN", "powerPinLevelAtWake=%d (pin=%d activeLow=%d)", (pwrPin >= 0) ? (int)digitalRead(pwrPin) : -1,
            pwrPin, (int)!BoardConfig::ACTIVE.input.powerActiveHigh);
  }
  switch (wakeupReason) {
    case HalGPIO::WakeupReason::PowerButton:
      LOG_DBG("MAIN", "Verifying power button press duration");
      // e39p1 只有 GPIO0 一个电源键(低有效): 允许单次短按直接唤醒,不要要求按住
      // 400ms,否则短按被拒→重新睡→用户感觉"要按两下/长按",唤醒很慢。
      // 其余板型沿用原逻辑(短按是否唤醒取决于 shortPwrBtn==SLEEP)。
      // 参数: duration=SETTINGS.getPowerButtonDuration()(仅非 e39p1 且未设 SLEEP 时作为下限校准);
      //       shortPressAllowed=true→verifyPowerButtonWakeup 走快速路径,不卡时长,直接认为唤醒有效。
      {
        // [修复 唤醒需多按 2026-08-04] e39p1 只有 GPIO0 一个电源键:改回短按即唤醒
        //   (shortPressAllowed=true),否则 500ms 长按被拒→重新睡→用户感觉"要按好几次/长按才醒"。
        //   其余板型保留长按校验(沿用原逻辑)。即"短按被拒→重睡"正是此前"唤醒慢/要按两下"的源头。
        const bool wakeOk =
            gpio.verifyPowerButtonWakeup(POWER_LONG_PRESS_MS, /*shortPressAllowed=*/BoardConfig::isE39P1());
        LOG_DBG("MAIN", "power-wake verify result=%d (needHoldMs=%lu)", (int)wakeOk, POWER_LONG_PRESS_MS);
        if (!wakeOk) {
          powerManager.startDeepSleep(gpio);  // 短按/未达长按 -> 回去睡
        }
      }
      break;
    case HalGPIO::WakeupReason::AfterUSBPower:
      LOG_DBG("MAIN", "Wakeup reason: After USB Power");
      powerManager.startDeepSleep(gpio);  // USB 上电导致冷启 -> 回去睡
      break;
    case HalGPIO::WakeupReason::AfterFlash:
    case HalGPIO::WakeupReason::Other:
    default:
      break;  // 正常继续启动
  }

  // 恢复刷机模式：开机时同时按住 UP + 电源键，直达 SD 卡刷机界面
  // (用于 USB 刷机被锁的设备，如部分 X3)
  bool recoveryFirmwareMode = false;
  LOG_DBG("MAIN", "Starting before wakeupReason");
  if (wakeupReason == HalGPIO::WakeupReason::PowerButton) {
    // 等按键状态稳定(~500ms，HalGPIO 约定 boot 后需约半秒才准)
    const unsigned long settleStart = millis();
    while (millis() - settleStart < 500) {
      gpio.update();
      delay(10);
    }
    if (gpio.isPressed(HalGPIO::BTN_UP)) {  // UP 仍按住？
      recoveryFirmwareMode = true;
      LOG_INF("MAIN", "Recovery firmware mode (UP + POWER held at boot)");
    }
  }
  LOG_DBG("MAIN", "Starting after wakeupReason");
  LOG_DBG("MAIN", "Starting CrossPoint version " CROSSPOINT_VERSION);

  // 解析唯一的"开机呈现方式"决策(只解析一次)
  //   模拟: isSilentReboot=true -> Silent；否则 APP_STATE.showBootScreen=false -> QuickResume；否则 Splash
  const BootResume resume = isSilentReboot              ? BootResume::Silent
                            : !APP_STATE.showBootScreen ? BootResume::QuickResume
                                                        : BootResume::Splash;
  bool allowFastInitialReaderRefresh = false;  // 是否允许阅读器首帧用快速刷新

  // 开机密码锁：仅完整冷启动(Splash)且 NVS 已存密码时拦截。锁屏活动解锁后自身进入主页。
  const bool showBootLock = (resume == BootResume::Splash && NvsStore::instance().hasBootPassword());

  setupDisplayAndFonts(resume != BootResume::Splash);  // Splash 才做清屏初始化
  // [BPWR 2026-11-06] P4 对照点: display.begin 全链路(EpdBus+UC8279 RST+sendConfig)完整走完的确认。
  //   死亡轮若缺这行而 P3 系列在 → 死在显示初始化内部; P3 系列全缺 → 死在进显示初始化之前。
  Serial.printf("[BPWR] t=%lums vbat=%dmV chg=%d P4-displayBegin-done\n", (unsigned long)millis(),
                powerManager.getBatteryMillivolts(), (int)analogReadMilliVolts(13));

  // [2026-10-12 全局方向] SETTINGS.orientation 从"仅阅读器内生效"升级为"全局 UI 方向":
  //   开机(SETTINGS.loadFromFile 已在 :935 完成)后立即应用, 之后所有画面(主页/设置/文件浏览器等)都按此方向渲染;
  //   阅读器 onExit 不再强制恢复 Portrait(见 Epub/TxtReaderActivity), 方向在整个会话期间保持一致。
  ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
  // [2026-10-13 诊断] 打印开机应用的方向值, 串口可确认"全局方向"是否真的执行:
  //   SETTINGS.orientation: 0=PORTRAIT 1=LANDSCAPE_CW 2=INVERTED(竖屏180) 3=LANDSCAPE_CCW;
  //   renderer 侧: 0=Portrait 1=LandscapeClockwise 2=PortraitInverted 3=LandscapeCounterClockwise(GfxRenderer.h 枚举序)。
  LOG_INF("MAIN", "Boot global orientation: SETTINGS.orientation=%u renderer=%d (2/2=PortraitInverted expected when set)",
          SETTINGS.orientation, static_cast<int>(renderer.getOrientation()));

  // [2026-11-07 用户指令"将默认深色模式的逻辑去掉"] 原"开机恒定全局深色"块已整体删除:
  //   不再开机 display.setInverted(true), 系统默认白底黑字。开机主流程不应用任何反色;
  //   深色只在进入阅读器时按持久化开关 SETTINGS.readerDarkMode 应用(2026-11-23 用户指令
  //   "深色做成记忆开关", 两个阅读器 onEnter 应用/onExit 恢复, 作用域限阅读会话)。

  // [2026-10-09] 开机确认: GPIO12(屏供电)与 GPIO16(系统总电源)此时都应已被拉高(HIGH)。
  //   GPIO16 由 main.cpp:815 的 holdPowerRails() 拉高; GPIO12 由 display.begin()→powerOn 拉高(setupDisplayAndFonts)。
  {
    const int panelPwrPin = BoardConfig::ACTIVE.display.powerEnable;  // e39p1 运行时 = 12
    LOG_INF("MAIN", "Power rails at boot: GPIO12/panel=%d GPIO16/system=%d",
            (panelPwrPin >= 0 ? (int)digitalRead((uint8_t)panelPwrPin) : -1),
            (int)digitalRead(GPIO_NUM_16));
  }

  switch (resume) {
    case BootResume::Silent:
      // 跳过开机动画：下方路由块会选目标活动；屏上保留重启前的弹窗直到首绘
      break;
    case BootResume::QuickResume:
      // 一次性：重新武装"下次开机显示动画"，先存盘(防首绘卡死陷入无帧循环)
      APP_STATE.showBootScreen = true;
#ifndef E39P1_NO_SD
      APP_STATE.saveToFile();
      if (loadSleepFrameBuffer()) {                             // 成功读回睡眠帧？
        const bool useDifferentialRefresh = gpio.deviceIsX3();  // X3 用差分刷新
        if (useDifferentialRefresh) {
          // X3 的 begin() 会清控制器 RAM，先把保存帧设为基线，再覆盖成加载图标
          renderer.cleanupGrayscaleWithFrameBuffer();
        }
        // 在底部画"加载中"图标
        const auto pageHeight = renderer.getScreenHeight();
        renderer.drawImage(LoadingIcon, 0, pageHeight - LOADINGICON_HEIGHT, LOADINGICON_WIDTH, LOADINGICON_HEIGHT);
        if (useDifferentialRefresh) {
          renderer.displayGrayscaleBase(HalDisplay::FAST_REFRESH);  // X3 快速刷新
          allowFastInitialReaderRefresh = true;
        } else {
          renderer.displayBuffer(HalDisplay::FAST_REFRESH);  // 其它：差分 DU，不黑闪
        }
      } else {
        activityManager.goToBoot();  // 帧文件缺失 -> 退回开机动画
      }
#else
      // [PSRAM 实验] 无 SD: 睡眠帧存不进也读不出, 直接走开机动画
      activityManager.goToBoot();
#endif
      break;
    case BootResume::Splash:
      if (showBootLock) {
        activityManager.goToBootLock();  // 有开机密码 -> 锁屏活动(解锁后进入主页)
      } else {
        activityManager.goToBoot();  // 正常开机动画
      }
      break;
  }
  LOG_INF("MAIN", "BootResume=%d (Splash=0 Silent=1 QuickResume=2) showBootLock=%d", static_cast<int>(resume),
          (int)showBootLock);
  // 启动后路由：决定第一个活动(开机锁屏时跳过, 由 BootLockActivity 解锁后进入主页)
  if (!showBootLock) {
    // [2026-10-26 预算保鲜·陈旧计数拦截开书修复] TXT 构建重启预算(RTC_NOINIT)跨软重启/深睡一直存活,
    //   但只在"本次开机是 TXT 重启链延续(reopen type 11-13)"时才有意义。其它任何开机(冷启动/深睡唤醒/
    //   其它原因的静默重启)一律清零计数 —— 否则前一轮循环留下的陈旧满额计数会把用户之后【正常打开书】
    //   的静默重启直接拦在门外(实测: count=3 残留数小时后, 重开书路由直接 "budget exhausted, going
    //   home", reader 都不进)。链内正常累加/命中完整缓存清零逻辑不变(见下方 type 11-13 分支)。
    {
      const uint8_t rtNow = NvsStore::instance().getReopenType();
      const bool txtChainContinues =
          (resume == BootResume::Silent && rtNow >= 11 && rtNow <= 13);
      if (!txtChainContinues && txtBuildRestartMagic == TXT_BUILD_RESTART_MAGIC &&
          txtBuildRestartCount != 0) {
        LOG_INF("MAIN", "TXT build-restart budget reset (stale count=%u from previous session)",
                (unsigned)txtBuildRestartCount);
        txtBuildRestartCount = 0;
      }
    }
    if (recoveryFirmwareMode) {
      // 恢复刷机模式：跳过常规主页/阅读器，直接进 SD 刷机选择界面
      activityManager.replaceActivity(
          std::make_unique<SdFirmwareUpdateActivity>(renderer, mappedInputManager, /*recoveryMode=*/true));
    } /*else if (HalSystem::isRebootFromPanic()) {
      activityManager.goToCrashReport();  // 从 panic 重启 -> 崩溃报告页
    } else if (!NvsStore::instance().hasShownFirstBootScanQR()) {
      // [2026-08-29 用户要求] 首次开机主动打开 ScanQR(扫码配对)界面。
      //   放在 recoveryFirmwareMode / panic 之后: 这两个是异常路径, 优先级更高, 不能被扫码页挡住。
      //   判定只看 NVS 标记(不看 resume): 标记不存在 = 这台机器从未展示过, 无论冷启动/静默重启都开扫码页;
      //   展示过一次后标记=1, 后续所有启动都跳过这里, 落到下面原有的常规路由。
      //   用 NVS 而非 settings.json/APP_STATE 是因为它不依赖 SD 卡 —— 未插卡时也能正确记住"已展示过"。
      // 作用: gotoVRCodeActivity() 进入扫码传输页(与 CMD:VR 同一个入口, 见 ActivityManager.cpp:328)。
      activityManager.gotoVRCodeActivity();
      // 作用: setShownFirstBootScanQR() 把标记写 NVS(fbsqr=1), 下次 setup() 读到这里为 true 就不再进扫码页。
      //       注意: 先跳转再写标记 —— 即使本次扫码页崩溃重启, 标记已落盘, 不会卡在"每次开机都弹扫码"的死循环。
      NvsStore::instance().setShownFirstBootScanQR();
      LOG_INF("MAIN", "First boot: opening ScanQR screen (flag written to NVS)");
    }*/
    else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_PHONE_TRANSFER) {
      // [WEB 低堆重启 2026-09-01] Web 服务堆闸门触发的静默重启: 跳过开机动画, 直达 Phone Transfer 页。
      //   防循环: 预算内(计数可信且 <= WEB_HEAP_RESTART_MAX)才直进; 超预算则退回主页,
      //   避免"重启后很快又 low heap -> 再重启"无限循环。
      if (webHeapRestartMagic == WEB_HEAP_RESTART_MAGIC && webHeapRestartCount <= WEB_HEAP_RESTART_MAX) {
        // [2026-11-24 用户拍板·传书页用内置简体字] 【本页不加载 SD 字库, 不调 catch-up】
        //   页面中文(全部 UI_12 固定文案)由开机 flash 烘焙简体字库(NOTOSANSSC_UI_14,
        //   ~778 个 UI 文案用字)整串覆盖 —— 与 1.3.0 相同, 零 SD 占用。
        //   曾两次尝试在本页加载 SD 字库跟随"我的字体": ①全量 26KB(实测 onEnter free
        //   156084→129772, 稳态 largest 30.9→6.9KB); ②UI-only 单实例仍 20.4KB([SDFCATCHUP]
        //   实测: 挂载 5252B + 14pt 实例 15120B, 稳态 largest 仅 16.9KB) —— 都把 Web 服务的
        //   /files 大目录 JSON(20KB 堆闸门)逼到 503"内存不足"边缘, 传书功能本身受伤。
        //   结论: 传书页那 15~20KB 不是"显示简体中文"的需要(SD 字库没加载时中文照样画),
        //   纯粹是"跟随新字体"的外观需要 —— 用户权衡后砍掉。
        //   【兜底】Activity onEnter 的 suppressForUiOnlyPage() 会卸载残留的 SD 字体
        //   (首页路径进来时 HomeActivity 已加载 ≈26KB)并抑制重载, 保证两条路径行为一致。
        //   阅读器/首页不受影响, 仍跟随激活字体。
        activityManager.replaceActivity(std::make_unique<PhoneTransferActivity>(renderer, mappedInputManager,
                                                                             /*returnNavPath=*/kNavSettings,
                                                                             /*returnListIndex=*/-1));
      } else {
        LOG_ERR("MAIN", "web low-heap restart budget exhausted (count=%u), going home instead",
                (webHeapRestartMagic == WEB_HEAP_RESTART_MAGIC) ? webHeapRestartCount : 0u);
        activityManager.goHome();  // 超预算: 回主页交给用户, 不再自动进传书页
      }
    } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_READER) {
      // [SD 守卫 + 续开修复 2026-10-27] 原代码用 Storage.ready() 直接门控：静默重启后 SD 往往
      //   尚未挂载(挂载被推迟到 HomeActivity 后台轮询), 导致本分支被跳过 → 落到 Home,
      //   章节跳转 / 翻页触发的"OOM 静默重启回阅读器"全部失效(用户实测: 选章后黑屏重启回主页)。
      //   改为 ensureSdReadyForReopen(): SD 未挂则补挂 + 补读 SD store(含 APP_STATE.openEpubPath 这本书路径),
      //   挂载失败才回主页兜底。无卡时 openEpubPath 为空 → 同样回主页, 不会进空白阅读器(保留原 2026-07-31 守卫意图)。
      //   注: 跳转目标章节(spine)由 EpubReaderActivity 在 OOM 重启前已落盘到 progress.bin, 重开后 loadProgress 据此恢复。
      if (ensureSdReadyForReopen() && !APP_STATE.openEpubPath.empty()) {
        // [2026-11-30 EPUB 开书必重启] 本路由 = OOM/章节跳转等"阅读会话内静默重启回阅读器"
        //   的重开(fromEntryRestart=true): 堆已全新, 进书堆闸必须跳过 —— 否则 EPUB 无条件
        //   闸会再触发一次跳板重启(白多一次 ~2s 重启, 结果一样)。
        activityManager.goToReader(APP_STATE.openEpubPath, /*allowFastInitialRefresh=*/false,
                                   ReaderOrigin::None, /*fromEntryRestart=*/true);  // 静默重启且目标=阅读器且有书 -> 回阅读器
      } else {
        LOG_ERR("MAIN", "Reader reopen failed (no SD or no open book), going home");
        activityManager.goHome();
      }
    } else if (resume == BootResume::Silent && navPath[0] != '\0' &&
               strncmp(navPath, kNavComputerTransfer, static_cast<size_t>(kNavPathMaxLen)) == 0) {
      // [导航记录 2026-09-20] 静默重启前最后所在界面 = 电脑传书(Computer Transfer):
      //   重进 CrossPointWebServerActivity(computerTransferEntry + 自动连网起 Web), 与设置→
      //   Transfer Methods→Computer Transfer 入口完全同构。与 reopnT=4 共用 transferRestartCount
      //   预算(连续超 TRANSFER_RESTART_MAX 退回主页防死循环); 服务启动成功时
      //   transferRestartBudgetReset() 清零。先清空 navPath 防重复/误判, 再按预算决定直进或退回主页。
      navPath[0] = '\0';  // 消费一次, 避免下次普通启动误判(本分支只在 Silent 下生效)
      if (transferRestartMagic == TRANSFER_RESTART_MAGIC && transferRestartCount >= TRANSFER_RESTART_MAX) {
        LOG_ERR("MAIN", "Computer Transfer nav restart budget exhausted (count=%u), going home instead",
                transferRestartCount);
        activityManager.goHome();  // 超预算: 回主页交给用户
      } else {
        if (transferRestartMagic != TRANSFER_RESTART_MAGIC) {
          transferRestartCount = 0;  // 冷启动残留随机值 -> 先归零再累加
        }
        ++transferRestartCount;                         // 防循环计数 +1
        transferRestartMagic = TRANSFER_RESTART_MAGIC;  // 打上"计数可信"魔数
        LOG_INF("MAIN", "Silent reboot restore to Computer Transfer (nav restart #%u)", transferRestartCount);
        // [2026-11-24 用户拍板·传书页用内置简体字] 本页不加载 SD 字库(理由与实测数据见
        //   上方 PhoneTransfer 分支注释), 中文走 flash 烘焙简体字;
        //   Activity onEnter 的 suppressForUiOnlyPage() 兜底卸载 + 抑制重载。
        // [2026-11-06 对齐手机传书] 补 returnNavPath_=kNavSettings / returnListIndex_=3:
        //   原构造不传 → CrossPointWebServerActivity.h 默认 returnNavPath_=kNavHome → 本页 onExit
        //   recordNavigation(kNavHome) → 用户退出电脑传书后回主页。现改为回设置列表并选中"传输方式"
        //   (索引 3, 与 type=3 手机传书分支同一约定), 由 onExit 的 recordNavigation 写入导航记录,
        //   退出驱动的静默重启后落回设置。
        // [2026-11-10 退出回设置] launchOverSettings 把设置页(定位"传输方式"项)垫到栈底:
        //   FLASH_SOFT_DU 下本页退出为就地回收(不重启), finish() 弹栈直接回设置并选中"传输方式",
        //   不再弹空栈落主页(旧 replaceActivity 单 Activity 上栈的问题)。
        activityManager.launchOverSettings(
            std::make_unique<CrossPointWebServerActivity>(
                renderer, mappedInputManager, /*autoConnectWifi=*/true, /*computerTransferEntry=*/true,
                /*startAsHotspot=*/false, /*returnNavPath=*/kNavSettings, /*returnListIndex=*/3),
            /*settingsFocusIndex=*/3);
      }
    // [2026-10-16 撤回] PhonePush 按路径续开(type=1)分支已删除: 静默重启后 SD 卡尚未就绪, 续开必失败, 故不再写/读 type=1(详见 PhonePushActivity::onExit)。
    } else if (resume == BootResume::Silent && navPath[0] != '\0' &&
               strncmp(navPath, kNavVrCode, static_cast<size_t>(kNavPathMaxLen)) == 0) {
      // [导航记录 2026-09-20] 静默重启前最后所在界面 = VRCode 配对页: 重进 VRCodeActivity
      //   (扫码绑定/传书页), 与设置→Scan QR / CMD:VR 入口完全同构。复用 VR BLE 失败重启预算
      //   vrBleRestartCount(连续超 VR_BLE_RESTART_MAX 退回主页防死循环); 建栈成功时
      //   vrcodeBleRestartBudgetReset() 清零。先清空 navPath 防重复/误判, 再按预算决定直进或退回主页。
      //   本分支为优先通道, 下方 reopnT==2 分支保留作兜底(旧机制不删)。
      navPath[0] = '\0';  // 消费一次, 避免下次普通启动误判(本分支只在 Silent 下生效)
      if (vrBleRestartMagic == VR_BLE_RESTART_MAGIC && vrBleRestartCount >= VR_BLE_RESTART_MAX) {
        LOG_ERR("MAIN", "VRCode nav restart budget exhausted (count=%u), going home instead", vrBleRestartCount);
        activityManager.goHome();  // 超预算: 回主页交给用户
      } else {
        if (vrBleRestartMagic != VR_BLE_RESTART_MAGIC) {
          vrBleRestartCount = 0;  // 冷启动残留随机值 -> 先归零再累加
        }
        ++vrBleRestartCount;                         // 防循环计数 +1
        vrBleRestartMagic = VR_BLE_RESTART_MAGIC;    // 打上"计数可信"魔数
        LOG_INF("MAIN", "Silent reboot restore to VRCode (nav restart #%u)", vrBleRestartCount);
        // [2026-11-24 字体回落修复] VRCodeActivity 无 sdFontSystem.begin() 调用(旧注释
        //   "VRCode 不读 SD, 无需 SD 守卫"在【功能依赖】层面成立, 但【字体依赖】层面已过时:
        //   页面中文文案靠 UI_12 fallback, SD 字体加载后 fallback 才是全量字库)。
        //   字体加载放在 gotoVRCodeActivity() 之前 = BLE/Wi-Fi 建栈之前, 堆最充裕。
        ensureSdFontsForUiOnlyReopen("VRCode");
        activityManager.gotoVRCodeActivity();  // 直接重进配对页(QR + BLE)
      }
    } else if (resume == BootResume::Silent && NvsStore::instance().getReopenType() == 2) {
      // [2026-09-14 VRCode BLE 失败重启] VRCodeActivity 的 NimBLE 建栈失败时, 重启前已把
      //   type=2 写入 NVS —— 此处读到 type=2 就直接重进配对页(软重启后堆干净, 建栈大概率成功),
      //   不让用户再手点一遍。防循环: 连续按此路径重启超过 VR_BLE_RESTART_MAX(3) 次退回主页,
      //   避免"BLE 硬件性故障"造成的无限重启; 建栈成功时 VRCodeActivity 会调
      //   vrcodeBleRestartBudgetReset() 清零计数, 预算只对连续失败生效。
      //   先 clearReopen() 再跳转: 即使本页再次失败重启, 记录已归 0(type 由 VRCodeActivity
      //   失败时重新写), 路由状态不留残余。
      NvsStore::instance().clearReopen();
      if (vrBleRestartMagic == VR_BLE_RESTART_MAGIC && vrBleRestartCount >= VR_BLE_RESTART_MAX) {
        LOG_ERR("MAIN", "VR BLE restart budget exhausted (count=%u), going home instead", vrBleRestartCount);
        activityManager.goHome();  // 超预算: 回主页交给用户, 不再自动进配对页
      } else {
        if (vrBleRestartMagic != VR_BLE_RESTART_MAGIC) {
          vrBleRestartCount = 0;  // 冷启动残留随机值 -> 先归零再累加
        }
        ++vrBleRestartCount;                       // 防循环计数 +1
        vrBleRestartMagic = VR_BLE_RESTART_MAGIC;  // 打上"计数可信"魔数
        LOG_INF("MAIN", "Silent reboot re-enter VRCode (BLE restart #%u)", vrBleRestartCount);
        // [2026-11-24 字体回落修复] 与上方 kNavVrCode 分支同款: BLE 失败重启直进配对页,
        //   页面中文依赖 UI_12 fallback, 需在 BLE 建栈前补齐 SD 字体加载(软失败)。
        ensureSdFontsForUiOnlyReopen("VRCode(BLE)");
        activityManager.gotoVRCodeActivity();  // 直接重进配对页(QR + BLE)
      }
    } else if (resume == BootResume::Silent && (NvsStore::instance().getReopenType() == 14 ||
                                                NvsStore::instance().getReopenType() == 15)) {
      // [2026-11-10 扫码入口静默重启] 设置→扫码绑定(14)/扫码重新配网(15) 打开即静默重启
      //   (与传书三分支完全同构: NimBLE+Wi-Fi 建栈是重内存事件, 入口重启给全新堆),
      //   重启后按 type 直进 VRCodeActivity 对应模式(14=绑定: 默认标题/带注意事项;
      //   15=重新配网: STR_QR_RECONFIG_TITLE 标题 + ":wifiReset" 后缀 + 精简步骤文案),
      //   并用 launchOverSettings 把设置页(定位到本项: ScanQr=1 / ScanQrReconfig=2)垫到栈底 ——
      //   FLASH_SOFT_DU 下本页退出为就地回收, finish() 弹栈回设置并选中本项, 不再落主页。
      //   本分支为用户主动入口的一次性路由, 不占用 vrBleRestart 预算(该预算只管 BLE 建栈
      //   失败的内部重启, 由 kNavVrCode/reopnT==2 分支消费)。
      //   [2026-11-24 字体回落修复] 旧注释"VRCode 不读 SD, 无需 SD 守卫"已过时: 本页虽然
      //   【功能】上不读 SD, 但【中文显示】依赖 UI_12 fallback —— 本路径跳过 Home 且 boot 期
      //   begin() 被 Storage 闸门跳过 → fallback 停留 flash 小字库, 标题"扫码绑定设备"/步骤
      //   文案回落内置字体(用户实测: 切 SD 字体后静默重启进本页, 中文变回内置字体)。
      //   按 NVS sdFontFamilyName 闸门按需补挂 SD + 加载字体 + 覆盖 fallback(软失败),
      //   时机在 BLE/Wi-Fi 建栈之前, 堆最充裕(详见 ensureSdFontsForUiOnlyReopen 文档)。
      //   先 clearReopen() 再跳: 记录归 0, 路由状态不留残余(与传书三分支同款)。
      const uint8_t qrType = NvsStore::instance().getReopenType();
      NvsStore::instance().clearReopen();
      const bool reconfig = (qrType == 15);
      LOG_INF("MAIN", "Silent reboot re-enter VRCode (%s, entry restart)",
              reconfig ? "reconfig" : "pairing");
      ensureSdFontsForUiOnlyReopen("VRCode(entry)");
      activityManager.launchOverSettings(
          std::make_unique<VRCodeActivity>(renderer, mappedInputManager,
                                           /*returnNavPath=*/kNavSettings,
                                           /*returnListIndex=*/reconfig ? 2 : 1,
                                           /*titleId=*/reconfig ? StrId::STR_QR_RECONFIG_TITLE
                                                                : StrId::STR_HOME_SCAN_QR,  // [2026-11-10 用户指令] 标题改"扫码绑定设备"(原 STR_PHONE_PAIRING="手机配对")
                                           /*appendWifiReset=*/reconfig,
                                           /*stepId=*/reconfig ? StrId::STR_QR_RECONFIG_STEP
                                                               : StrId::STR_QR_STEP_SCAN,
                                           /*showNotes=*/!reconfig),
          /*settingsFocusIndex=*/reconfig ? 2 : 1);
    } else if (resume == BootResume::Silent && (NvsStore::instance().getReopenType() == 16 ||
                                                NvsStore::instance().getReopenType() == 17)) {
      // [2026-11-10 更新入口静默重启] 设置→系统更新(16)/字体更新(17) 打开即静默重启
      //   (与传书三分支/扫码两分支完全同构: 重启给更新页一个全新堆), 重启后按 type 直进
      //   对应更新页, 并用 launchOverSettings 把设置页(定位到本项)垫到栈底 —— 更新页退出
      //   (onExit 记录 kNavSettings+本项索引静默重启)回设置列表并选中本项。
      //   定位索引依据 getDeviceSettingsList() 0-based 顺序: ... SyncAppGuide=16,
      //   MyFonts=17, FontUpdate=18, SyncSystemUpdate=19
      //   ([2026-11-23] 新增 MyFonts 插在 FontUpdate 前, 17/18 整体 +1;
      //   [2026-11-19] VoiceToText 入口已隐藏, 索引不计;
      //   注: E39P1_NO_ROPWD 宏会整体上移 2, 本工程 env 未定义)。
      //   本分支为用户主动入口的一次性路由, 无防循环预算(更新页自身退出走 kNavSettings 导航分支)。
      //   先 clearReopen() 再跳: 记录归 0, 路由状态不留残余(与 14/15 分支同款)。
      const uint8_t updType = NvsStore::instance().getReopenType();
      NvsStore::instance().clearReopen();
      LOG_INF("MAIN", "Silent reboot re-enter %s (entry restart)",
              (updType == 16) ? "SystemUpdate" : "FontUpdate");
      // [2026-11-10 SD 守卫] 更新页依赖 SD 卡(固件/字体包下载落到 SD 的 /Cloud 等目录):
      //   静默重启后 SD mount 被推迟到 HomeActivity 后台轮询, 直进更新页会在下载/校验时踩
      //   "无 SD"。ensureSdReadyForReopen(): 已挂载零开销放行; 未挂则补挂 + 补读 SD store +
      //   重扫 SD 字体。无卡/挂载失败 → 回主页兜底(与 reopenType 6/7/8 分支同策略);
      //   记录已在上方 clearReopen 归 0, 兜底重启也不会陷入死循环。
      if (ensureSdReadyForReopen()) {
        if (updType == 16) {
          activityManager.launchOverSettings(
              std::make_unique<SystemUpdateActivity>(renderer, mappedInputManager,
                                                     /*returnNavPath=*/kNavSettings,
                                                     /*returnListIndex=*/18),  // 回设置并选中"System Update"([2026-12-02 修正] 设置菜单隐藏 Power-off Screen 后 19→18)
              /*settingsFocusIndex=*/18);                                     // 设置页垫栈底并选中本项
        } else {
          activityManager.launchOverSettings(
              std::make_unique<FontUpdateActivity>(renderer, mappedInputManager,
                                                   /*returnNavPath=*/kNavSettings,
                                                   /*returnListIndex=*/17),    // 回设置并选中"Font Update"([2026-12-02 修正] 设置菜单隐藏 Power-off Screen 后 18→17)
              /*settingsFocusIndex=*/17);                                     // 设置页垫栈底并选中本项
        }
      } else {
        LOG_ERR("MAIN", "SD not ready for %s reopen, falling back to Home",
                (updType == 16) ? "SystemUpdate" : "FontUpdate");
        activityManager.goHome();
      }
    } else if (resume == BootResume::Silent && NvsStore::instance().getReopenType() == 18) {
      // [2026-11-11 Wi-Fi 入口静默重启] 设置→Wi-Fi(18) 打开即静默重启(与传书 3/4/5、扫码 14/15、
      //   更新 16/17 七个既有入口完全同构, Wi-Fi 为第 8 个): 重启给 Wi-Fi 扫描/连接一个全新堆,
      //   重启后按 type 直进 WifiSelectionActivity, 并用 launchOverSettings 把设置页(定位到
      //   本项)垫到栈底 —— 页面退出(选中网络/Back)弹栈回设置并选中本项。
      //   定位索引依据 getDeviceSettingsList() 0-based 顺序: Language=0, ScanQr=1,
      //   ScanQrReconfig=2, TransferMethods=3, Wifi=4([2026-11-19] VoiceToText 入口已隐藏,
      //   5→4 回滚; 恢复语音转文字后 Wifi=5, 注: E39P1_NO_ROPWD 宏会整体上移 2, 本工程 env 未定义)。
      //   本分支为用户主动入口的一次性路由, 无防循环预算。
      //   [2026-11-13 中文 SSID 修复] 原注释"WifiSelection 不读 SD, 无需 SD 守卫"只在
      //   【功能依赖】层面成立, 在【字体依赖】层面是错的: 本路径跳过 Home, 而 boot 不探 SD,
      //   故卡未挂载 → SdCardFontSystem::begin() 被闸门跳过 → setupUiFallbacks() 从未执行 →
      //   UI_12_FONT_ID 的 CJK 回退仍是 flash 烘焙小字库(仅 UI 文案用字), 中文 SSID 必然缺字。
      //   修法: 构造 Activity 【之前】补一次 ensureSdReadyForReopen()(Storage.begin() 挂载 +
      //   sdFontSystem.begin() 重扫并按名加载 SD 中文字体 + 覆盖 UI CJK fallback);
      //   [方案 A] 该调用带 NVS 字体配置前置闸门, 详见下方 #ifndef 块, 不是无条件执行。
      //   ⚠️ 与 16/17/19 分支不同, 这里【软失败】: 失败只打日志、不 goHome —— 配网完全不吃 SD,
      //   没插卡的用户也必须能进 Wi-Fi(退回 flash 字体, 只是生僻中文仍显示不全)。
      //   E39P1_NO_SD(PSRAM 实验 env)下 SDMMC 与 GPIO33-37 硬冲突, 连 Storage.begin() 都不能调。
      //   先 clearReopen() 再跳: 记录归 0, 路由状态不留残余(与 14/15 分支同款)。
      //   autoConnect=false(2026-08-22 用户要求): 进入后不自动连历史 ssid, 由用户在列表内点选,
      //   与设置页原入口构造参数保持一致。
      NvsStore::instance().clearReopen();
      LOG_INF("MAIN", "Silent reboot re-enter WifiSelection (entry restart)");
#ifndef E39P1_NO_SD
      // [2026-11-13 方案 A] 前置闸门: 只有"本机确实配置过 SD 字体"才值得为显示中文 SSID
      //   去按需挂载 SD。判据用 NVS 里的 SETTINGS.sdFontFamilyName —— 不依赖 SD 卡,
      //   setup() 的 SETTINGS.loadFromFile()(:1225) 之后即可读, 零硬件开销;
      //   CrossPointSettings.h:399 kPersistToNvs=true → saveToFile/loadFromFile 走 NVS(Preferences),
      //   与 Storage.begin()/SD 挂载完全解耦; 本分支在 :1686, 顺序上必在回读之后。
      //   ⚠️ 不能用 Storage.exists("/.fonts") 当闸门: HalStorage::exists()(lib/hal/HalStorage.cpp:91)
      //   → SDCardManager::exists()(SDCardManager.h:58) → vol().exists(path), 无 initialized 守卫;
      //   本分支恰恰是"卡还没挂、卷未 begin"的时刻, exists() 恒 false → 会把修复整个废掉。
      //   本板型也没有 card-detect 引脚(SDMMC slot 未配 SDMMC_SLOT_FLAG_CD), 无法零成本探卡。
      //   效果: 无卡 / 从未装过字体的用户 → 标记为空 → 完全不碰 SD, 省掉 Storage.begin()
      //   一轮失败约 3.8s(SdmmcBlockDevice.cpp:52/67), 且他们本来就没有 CJK 字体可用;
      //   装过字体的用户 → 标记非空 → 挂载 + begin() 加载中文字体 + 覆盖 UI_12 CJK fallback。
      //   配套: SdCardFontSystem.cpp 自动选中 CJK 家族后会 SETTINGS.saveToFile() 落盘本字段,
      //   避免"全靠自动选字体、从未手动选过"的设备每次开机都被闸门误杀。
      // 作用: ensureSdReadyForReopen() -> bool —— 见 :586 文档块。此处只需它的【副作用】
      //   (挂载 SD + 补读 store + 重扫/加载 SD 中文字体 + 注册 UI_12_FONT_ID 的 CJK fallback),
      //   返回值不作为进入 Wi-Fi 的前置条件(配网不吃 SD, 无卡也必须能进)。
      if (SETTINGS.sdFontFamilyName[0] != '\0') {
        if (!ensureSdReadyForReopen()) {
          LOG_INF("MAIN", "SD not ready for WifiSelection reopen; CJK SSIDs fall back to flash font");
        }
      } else {
        LOG_INF("MAIN", "No SD font configured; skip on-demand SD mount for WifiSelection");
      }
#endif
      activityManager.launchOverSettings(
          std::make_unique<WifiSelectionActivity>(renderer, mappedInputManager,
                                                  /*autoConnect=*/false),
           /*settingsFocusIndex=*/4);  // 设置页垫栈底并选中"Wi-Fi"项([2026-11-19] VoiceToText 入口已隐藏, 5→4 回滚)
    } else if (resume == BootResume::Silent && NvsStore::instance().getReopenType() == 19) {
      // [2026-11-11 云端入口静默重启] Home→Cloud 打开即静默重启(用户指令"像 VRCodeActivity 一样",
      //   与传书 3/4/5、扫码 14/15、更新 16/17、Wi-Fi 18 八个既有入口同构): 重启给云端列表的
      //   esp_wifi_init + TLS 握手一个全新堆(实测拉列表把 largest 打到 ~30KB)。重启后直进
      //   PhonePushActivity(replaceActivity, 与 goToPhonePush 同构)。
      //   [2026-11-11 SD 守卫·用户质询补上] 本路径跳过了 Home(SD mount 被推迟到 HomeActivity
      //   后台轮询), 直进 PhonePush 时 SD 未挂载 —— 列表拉取本身不吃 SD, 但【下载落盘 /
      //   已下载书籍记录 / APP_STATE 等后续打开文件全依赖 SD】, 必须先补挂载。
      //   ensureSdReadyForReopen(): 已挂载零开销放行; 未挂则补挂 + 补读 SD store(最近阅读等) +
      //   重扫 SD 字体。无卡/挂载失败 → 回主页兜底(与 6/7/8/16/17 分支同策略);
      //   记录已在下方 clearReopen 归 0, 兜底重启不会陷入死循环。
      //   先 clearReopen() 再跳: 记录归 0, 路由状态不留残余(与 14/15 分支同款)。
      NvsStore::instance().clearReopen();
      LOG_INF("MAIN", "Silent reboot re-enter PhonePush (entry restart)");
      if (ensureSdReadyForReopen()) {
        activityManager.replaceActivity(
            std::make_unique<PhonePushActivity>(renderer, mappedInputManager));
      } else {
        LOG_ERR("MAIN", "SD not ready for PhonePush reopen, falling back to Home");
        activityManager.goHome();
      }
    } else if (resume == BootResume::Silent && NvsStore::instance().getReopenType() == 6) {
      // [2026-09-22 图片查看器静默重启恢复"上一界面"] ImageViewerActivity 退出时 _prevFb
      //   恢复失败(堆碎片化)触发 silentRestart 前, 已把 type=6 + 图片 SD 卡绝对路径写入 NVS ——
      //   此处读到 type=6 就重开文件浏览器并定位到该图片所在目录(选中本图), 实现"回到打开图片之前
      //   的界面 + 恢复其目录结构"(用户 09-22 明确要求, 此前 type=1 误重开图片已被否)。
      //   与 BmpViewerActivity::loop 的 Back 处理(goToFileBrowser(filePath))完全同构: FileBrowserActivity
      //   构造时若收到"文件路径"会自动 extractFolderPath 取父目录并 findEntry 选中该文件。
      //   先 clearReopen() 再跳转: 即使文件浏览器加载失败引发再次重启, 记录已归 0,
      //   不会陷入"重启->续开->失败->重启"的死循环(与其它 reopenType 分支同策略)。
      //   作用: getReopenPath(out) -> bool, 读出图片 SD 卡绝对路径。
      std::string reopenPath;
      NvsStore::instance().getReopenPath(reopenPath);
      NvsStore::instance().clearReopen();
      // [SD 守卫] 图片在 SD 上: 无卡 / 记录无路径 / 文件已被删时一律回主页(与其它分支同策略)。
      // [2026-10-26 修复] 静默重启后 SD 尚未挂载(SD mount 被推迟到 HomeActivity 后台轮询):
      //   ensureSdReadyForReopen() 补挂载 + 补读 SD store + 重扫 SD 字体(无卡/挂载失败返回 false → 回主页兜底)。
      if (ensureSdReadyForReopen() && !reopenPath.empty() && Storage.exists(reopenPath.c_str())) {
        LOG_INF("MAIN", "Silent reboot return to FileBrowser at: %s", reopenPath.c_str());
        activityManager.goToFileBrowser(reopenPath);  // 传文件路径 -> 文件浏览器自动定位到其目录并选中
      } else {
        LOG_ERR("MAIN", "Silent reboot return-to-browser record invalid (path=%s), going home", reopenPath.c_str());
        activityManager.goHome();
      }
    } else if (resume == BootResume::Silent && NvsStore::instance().getReopenType() == 7) {
      // [2026-09-04 阅读器静默重启恢复"上一界面"] PDF/EPUB/TXT/XTC 等阅读器退出时 _prevFb 恢复失败(堆碎片化)
      //   触发 silentRestart 前, 已把 type=7 + 文件 SD 卡绝对路径写入 NVS —— 此处读到 type=7 就重开文件浏览器
      //   并定位到该文件所在目录(选中本文件), 实现"回到打开文件之前的界面 + 恢复其目录结构"(与 ImageViewer
      //   的 reopenType==6 完全同构; 区别仅在来源: 6=图片查看器, 7=阅读器(文件浏览器/其它来源))。作用: getReopenPath(out)->bool 读出路径。
      //   从最近阅读(RecentBooks)打开的则由 type=8 分支回最近阅读界面; 从首页/PhonePush/Web 等"无目录来源"入口打开的由 type=9 分支回主页; 本分支仅覆盖文件浏览器来源。
      //   先 clearReopen() 再跳转: 即使文件浏览器加载失败引发再次重启, 记录已归 0, 不会陷入死循环。
      std::string reopenPath;
      NvsStore::instance().getReopenPath(reopenPath);
      NvsStore::instance().clearReopen();
      // [SD 守卫] 文件在 SD 上: 无卡 / 记录无路径 / 文件已被删时一律回主页(与其它分支同策略)。
      // [2026-10-26 修复] 静默重启后 SD 尚未挂载(SD mount 被推迟到 HomeActivity 后台轮询):
      //   ensureSdReadyForReopen() 补挂载 + 补读 SD store + 重扫 SD 字体(无卡/挂载失败返回 false → 回主页兜底)。
      if (ensureSdReadyForReopen() && !reopenPath.empty() && Storage.exists(reopenPath.c_str())) {
        LOG_INF("MAIN", "Silent reboot return to FileBrowser at: %s", reopenPath.c_str());
        activityManager.goToFileBrowser(reopenPath);  // 传文件路径 -> 文件浏览器自动定位到其目录并选中
      } else {
        LOG_ERR("MAIN", "Silent reboot return-to-browser record invalid (path=%s), going home", reopenPath.c_str());
        activityManager.goHome();
      }
    } else if (resume == BootResume::Silent && NvsStore::instance().getReopenType() == 8) {
      // [2026-09-23] 阅读器由"最近阅读"(RecentBooks)打开时, onExit 静默重启前已把 type=8 写入 NVS ——
      //   此处读到 type=8 就重进最近阅读界面(RecentBooksPickerActivity, 整行黑底反白), 实现"回到打开
      //   书之前的界面(最近阅读)", 而非一律回文件浏览器(与 type=7 同构, 区别仅在来源: 7=文件浏览器/其它,
      //   8=最近阅读)。[2026-10-23 合并] 原 RecentBooksActivity(线框+图标样式)已并入选择器, type=8 统一回选择器。
      //   作用: getReopenType()==8 即命中, 本分支不读 reopenPath(回最近阅读界面无需定位到某文件)。
      //   先 clearReopen() 再跳转: 即使最近阅读加载失败引发再次重启, 记录已归 0, 不会陷入死循环(与其它分支同策略)。
      NvsStore::instance().clearReopen();
      // [SD 守卫] 最近阅读书目均在 SD 上(RECENT_BOOKS 落盘于 SD): 无卡 / 未就绪时回主页(与其它分支同策略)。
      // [2026-10-26 修复] 静默重启后 SD 未挂载, ensureSdReadyForReopen() 补挂载+恢复(否则必回主页)。
      if (ensureSdReadyForReopen()) {
        LOG_INF("MAIN", "Silent reboot return to Recent Books");
        activityManager.goToRecentBooksPicker();  // 回到最近阅读界面
      } else {
        LOG_ERR("MAIN", "Silent reboot return-to-recent record (no SD), going home");
        activityManager.goHome();
      }
    } else if (resume == BootResume::Silent && NvsStore::instance().getReopenType() == 9) {
      // [2026-09-24] 阅读器由"首页/其它入口"(Home 继续阅读挂件、PhonePush、Web、KOReader 同步等)打开时,
      //   onExit 静默重启前已把 type=9 写入 NVS —— 此处读到 type=9 就回主页(HomeActivity), 而非错误地落入
      //   type=7 文件浏览器(用户 09-24 反馈: 不能什么都跳转 sdcard, 要记住上一级界面)。首页/其它入口没有
      //   "需定位的文件目录", 回主页才是最贴近"上一级界面"的恢复(与 type=7/8 完全同构, 区别仅在来源)。
      //   先 clearReopen() 再跳转: 即使主页加载失败引发再次重启, 记录已归 0, 不会陷入死循环(与其它分支同策略)。
      NvsStore::instance().clearReopen();
      activityManager.goHome();  // 回到主页(不读路径, 无需 SD 守卫)
    } else if (resume == BootResume::Silent && NvsStore::instance().getReopenType() >= 11 &&
               NvsStore::instance().getReopenType() <= 13) {
      // [2026-10-26 TXT 索引构建借帧重启][2026-10-27 扩展] 见 TxtReaderActivity::initializeReader(开书建索引
      //   借帧重启)与 ReaderActivity::silentRestartToReopenEpub(EPUB/MOBI 开书失败 loadEpub/loadMobi 返回
      //   nullptr 时重启重开): 两者都把 type(11/12/13 = 原来源界面 FileBrowser/RecentBooks/None) + 本书路径
      //   写入 NVS; 此处按路径重开阅读器(扩展名分派由 ReaderActivity::onEnter 完成, 格式无关), 并把
      //   readerOrigin_ 还原为原来源 → 重启后堆全新, TXT 命中完整缓存 / EPUB 重开进阅读器即
      //   txtBuildRestartBudgetReset() 清零, Back 路由仍回原来源界面(不退化回主页)。
      //   防循环预算 txtBuildRestart*(连续超 TXT_BUILD_RESTART_MAX 回主页)。SD 守卫 + clearReopen 防死循环。
      const uint8_t rt = NvsStore::instance().getReopenType();
      const ReaderOrigin reopenOrigin = (rt == 11) ? ReaderOrigin::FileBrowser
                                    : (rt == 12) ? ReaderOrigin::RecentBooks
                                                 : ReaderOrigin::None;
      std::string reopenPath;
      NvsStore::instance().getReopenPath(reopenPath);
      NvsStore::instance().clearReopen();
      // [2026-10-26 修复] 静默重启后 SD 尚未挂载(SD mount 被推迟到 HomeActivity 后台轮询):
      //   ensureSdReadyForReopen() 补挂载 + 补读 SD store + 重扫 SD 字体(无卡/挂载失败返回 false → 回主页兜底)。
      if (ensureSdReadyForReopen() && !reopenPath.empty() && Storage.exists(reopenPath.c_str())) {
        if (txtBuildRestartMagic == TXT_BUILD_RESTART_MAGIC && txtBuildRestartCount >= TXT_BUILD_RESTART_MAX) {
          LOG_ERR("MAIN", "TXT build-restart budget exhausted (count=%u), going home", txtBuildRestartCount);
          activityManager.goHome();  // 超预算: 回主页交给用户, 不再自动重开本书
        } else {
          if (txtBuildRestartMagic != TXT_BUILD_RESTART_MAGIC) {
            txtBuildRestartCount = 0;  // 冷启动残留随机值 -> 先归零再累加
          }
          ++txtBuildRestartCount;                         // 防循环计数 +1
          txtBuildRestartMagic = TXT_BUILD_RESTART_MAGIC; // 打上"计数可信"魔数
          LOG_INF("MAIN", "Silent reboot re-open same book (type=%u, restart #%u, origin=%d): %s",
                  rt, txtBuildRestartCount, static_cast<int>(reopenOrigin), reopenPath.c_str());
          // [2026-11-30 EPUB 开书必重启] 本路由 = 静默重启回来的重开(fromEntryRestart=true):
          //   进书堆闸必须跳过 —— EPUB 闸已改为"每次开书都跳板+静默重启", 重开后再过闸会
          //   无限重启循环(烧完 TXT_BUILD_RESTART_MAX=3 预算被赶回主页)。重启链内 TXT 的
          //   二次构建重启(索引借帧)不经本闸, 由 txtBuildRestart 预算独立防循环, 不冲突。
          activityManager.goToReader(reopenPath, /*allowFastInitialRefresh=*/false, reopenOrigin,
                                     /*fromEntryRestart=*/true);
        }
      } else {
        LOG_ERR("MAIN", "Silent reboot re-open-book record invalid (path=%s), going home", reopenPath.c_str());
        activityManager.goHome();
      }
    } else if (resume == BootResume::Silent && navPath[0] != '\0' &&
               strncmp(navPath, kNavSettings, static_cast<size_t>(kNavPathMaxLen)) == 0) {
      // [导航记录 2026-09-22] 静默重启前最后所在界面 = 设置列表(或刚从设置子页退出):
      //   子页(如 VRCode) onExit 已把 navPath 改写为 kNavSettings 并附上列表选中项 navIndex, 此处据此
      //   重进设置列表并定位到该 listIndex(而非主页、非首项), 实现"退出后回到上一页设置界面并停在原来那一项"。
      //   设置页是稳定页, 其 onEnter 不会触发低堆静默重启, 故无需防循环预算。
      navPath[0] = '\0';  // 消费一次, 避免下次普通启动误判(本分支只在 Silent 下生效)
      const int restoreIdx = (navIndex >= 0) ? static_cast<int>(navIndex) : 0;
      navIndex = -1;      // 消费 listIndex, 防后续误用
      LOG_INF("MAIN", "Silent reboot restore to Settings (nav, index=%d)", restoreIdx);
      // [2026-11-24 字体回落修复] 本路径同样跳过 Home → SD 字体未加载 → 设置列表中文回落
      //   flash 小字库。软失败 catch-up(设置页无卡也能进)。
      ensureSdFontsForUiOnlyReopen("Settings");
      activityManager.goToSettings(restoreIdx);  // 回到设置列表并定位到 listIndex 项
    } else if (resume == BootResume::Silent && navPath[0] != '\0' &&
               strncmp(navPath, kNavUsbDisk, static_cast<size_t>(kNavPathMaxLen)) == 0) {
      // [2026-11-03 U 盘静默重启] UsbDiskTransferActivity::onEnter 已 recordNavigation(kNavUsbDisk)。
      //   两类来源: ① 低堆闸门(进 U 盘时 largest<8KB, 堆严重碎片化)重启重进 —— 重启后堆全新必然过闸;
      //   ② 会话中途崩溃(WDT/OOM)恢复 —— USB 线还插着, 回 U 盘比掉设置页更贴近用户原意。
      //   防死循环: 连续超 USB_DISK_RESTART_MAX 次退回主页; 会话正常退出(onExit)时
      //   usbDiskRestartBudgetReset() 清零(预算只统计连续异常)。先消费 navPath 防重复/误判。
      //   [SD 守卫] 静默重启后 SD 挂载被推迟(HomeActivity 后台轮询), U 盘模式进 suspendForUsb
      //   前必须先有卡: ensureSdReadyForReopen() 补挂载(无卡/失败回主页兜底, 与 type=6/7/8 同策略)。
      navPath[0] = '\0';  // 消费一次, 避免下次普通启动误判(本分支只在 Silent 下生效)
      if (usbDiskRestartMagic == USB_DISK_RESTART_MAGIC && usbDiskRestartCount >= USB_DISK_RESTART_MAX) {
        LOG_ERR("MAIN", "U-disk restart budget exhausted (count=%u), going home instead", usbDiskRestartCount);
        activityManager.goHome();  // 超预算: 回主页交给用户, 不再自动进 U 盘
      } else {
        if (usbDiskRestartMagic != USB_DISK_RESTART_MAGIC) {
          usbDiskRestartCount = 0;  // 冷启动残留随机值 -> 先归零再累加
        }
        ++usbDiskRestartCount;                        // 防循环计数 +1
        usbDiskRestartMagic = USB_DISK_RESTART_MAGIC;  // 打上"计数可信"魔数
        LOG_INF("MAIN", "Silent reboot restore to U-disk (nav restart #%u)", usbDiskRestartCount);
        if (ensureSdReadyForReopen()) {
          // 与 SettingsActivity.cpp:565 的 U 盘入口完全同构(构造参数一致)。
          activityManager.replaceActivity(
              std::make_unique<UsbDiskTransferActivity>(renderer, mappedInputManager));
        } else {
          LOG_ERR("MAIN", "U-disk restore: SD not ready, going home");
          activityManager.goHome();
        }
      }
    } else if (resume == BootResume::Silent) {
      // [2026-09-14 传书页低堆重启] 三个传书入口起 Web 服务时"释放 _prevFb 后堆仍不足(<20KB)"
      //   触发的静默重启, 重启前已把 type 写入 NVS —— 此处按 type 重进对应传书页(不回主页):
      //     type=3 Phone Transfer  -> PhoneTransferActivity(手机传书: STA + QR + Web)
      //     type=4 Computer Transfer -> CrossPointWebServerActivity(autoConnectWifi + computerTransferEntry,
      //                              进入即自动连 Wi-Fi 起 Web 服务, 与设置→Transfer Methods→Computer
      //                              Transfer 入口完全同构)
      //     type=5 Other Transfer  -> CrossPointWebServerActivity(startAsHotspot=true) 直起热点
      //                              (与设置→传书→热点传书点击入口完全同构; 原 OtherTransferActivity 指南页
      //                               已不作为 reopen 目标, 改为由本页 Confirm 进入)
      //   三个分支共用 transferRestartCount 预算(连续超 3 次退回主页防死循环); 服务启动成功时
      //   transferRestartBudgetReset() 清零。先 clearReopen() 再跳: 记录归 0, 即使本页再次失败
      //   也由失败路径重新写 type, 路由状态不留残余。
      const uint8_t transferType = NvsStore::instance().getReopenType();
      if (transferType >= 3 && transferType <= 5) {
        NvsStore::instance().clearReopen();
        if (transferRestartMagic == TRANSFER_RESTART_MAGIC && transferRestartCount >= TRANSFER_RESTART_MAX) {
          LOG_ERR("MAIN", "Transfer low-heap restart budget exhausted (count=%u), going home instead",
                  transferRestartCount);
          activityManager.goHome();  // 超预算: 回主页交给用户, 不再自动进传书页
        } else {
          if (transferRestartMagic != TRANSFER_RESTART_MAGIC) {
            transferRestartCount = 0;  // 冷启动残留随机值 -> 先归零再累加
          }
          ++transferRestartCount;                         // 防循环计数 +1
          transferRestartMagic = TRANSFER_RESTART_MAGIC;  // 打上"计数可信"魔数
          LOG_INF("MAIN", "Silent reboot re-enter transfer page (type=%u, restart #%u)", transferType,
                  transferRestartCount);
          // [2026-11-24 用户拍板·传书页用内置简体字] 本页不加载 SD 字库(理由与两轮实测
          //   数据见上方 PhoneTransfer 分支注释): 固定中文文案走 flash 烘焙简体字,
          //   Activity onEnter 的 suppressForUiOnlyPage() 兜底卸载 + 抑制重载。
          //   阅读器/首页仍跟随激活字体, 不受影响。
          if (transferType == 3) {
            // [2026-11-03 修复] 手机传书经设置→传输方式子菜单进入, 退出后应回到设置列表并选中"传输方式"
            //   (SettingAction::TransferMethods)。其在 getDeviceSettingsList() 中的 0-based 索引为 3
            //   (Language=0, ScanQr=1, ScanQrReconfig=2, TransferMethods=3), 原硬编码 -1 会导致恢复时
            //   navIndex<0 落到 sel=0(语言)。把正确索引经 returnListIndex_ 带过去, onExit 的
            //   recordNavigation(kNavSettings, 3) 才能让重启后设置页定位到"传输方式"。
            // [2026-11-10 退出回设置] launchOverSettings 把设置页(定位"传输方式"项)垫到栈底:
            //   FLASH_SOFT_DU 下本页退出为就地回收(不重启), finish() 弹栈直接回设置并选中"传输方式",
            //   不再弹空栈落主页(旧 replaceActivity 单 Activity 上栈的问题)。
            activityManager.launchOverSettings(
                std::make_unique<PhoneTransferActivity>(renderer, mappedInputManager,
                                                        /*returnNavPath=*/kNavSettings,
                                                        /*returnListIndex=*/3),  // 手机传书 — 回到设置并选中"传输方式"
                /*settingsFocusIndex=*/3);
          } else if (transferType == 4) {
            // 与 SettingsActivity.cpp:482 的 Computer Transfer 入口同构(自动连网 + 专属头部)
            // [2026-11-06 对齐手机传书] 补 returnNavPath_=kNavSettings / returnListIndex_=3:
            //   原构造不传 → 默认 kNavHome → 退出电脑传书回主页。现回设置列表并选中"传输方式"
            //   (索引 3), 与上方 type=3 手机传书分支完全同构。
            // [2026-11-10 退出回设置] 同 type=3: launchOverSettings 垫设置页(定位"传输方式"项)到栈底,
            //   就地退出 finish() 弹栈回设置, 不再弹空栈落主页。
            activityManager.launchOverSettings(
                std::make_unique<CrossPointWebServerActivity>(
                    renderer, mappedInputManager, /*autoConnectWifi=*/true, /*computerTransferEntry=*/true,
                    /*startAsHotspot=*/false, /*returnNavPath=*/kNavSettings, /*returnListIndex=*/3),
                /*settingsFocusIndex=*/3);
          } else {
            // [2026-10-29] 热点传书: 直起 CrossPointWebServerActivity(startAsHotspot=true),
            //   与设置→传书→热点传书点击入口完全同构(不再落回 OtherTransferActivity 指南页)。
            //   低堆重启(type=5)同样受益: 直接续起热点而非掉到指南页。transferRestartBudget 仍生效防死循环。
            // [2026-11-06 对齐电脑/手机传书] 补 returnNavPath_=kNavSettings / returnListIndex_=3:
            //   原构造不传 → 默认 kNavHome → 退出热点传书回主页。现回设置列表并选中"传输方式"
            //   (索引 3), 与 type=3/4 分支完全同构。
            // [2026-11-10 退出回设置] 同 type=3/4: launchOverSettings 垫设置页到栈底,
            //   就地退出 finish() 弹栈回设置并选中"传输方式"。
            activityManager.launchOverSettings(
                std::make_unique<CrossPointWebServerActivity>(
                    renderer, mappedInputManager, /*autoConnectWifi=*/false, /*computerTransferEntry=*/false,
                    /*startAsHotspot=*/true, /*returnNavPath=*/kNavSettings, /*returnListIndex=*/3),
                /*settingsFocusIndex=*/3);
          }
        }
      } else {
        activityManager.goHome();  // 静默重启目标=主页(或阅读器但无书) -> 主页
      }
    } else if (APP_STATE.resumeActivity == "Settings" && resume == BootResume::QuickResume && Storage.ready() &&
               !mappedInputManager.isPressed(MappedInputManager::Button::Back)) {
      // [修复 唤醒回设置 2026-08-04] 深度睡眠是整片复位,活动栈丢失。睡前停在设置界面时,
      // QuickResume 唤醒直接回到设置而非主页。仅 QuickResume 生效,冷启动(Splash)不读该
      // 标志,避免用陈旧值误入设置。
      activityManager.goToSettings();
    } else if (!Storage.ready() || APP_STATE.openEpubPath.empty() || !APP_STATE.lastSleepFromReader ||
               mappedInputManager.isPressed(MappedInputManager::Button::Back) ||
               APP_STATE.readerActivityLoadCount > 0 ||
               resume == BootResume::Splash) {  // [2026-08-29 修复] 冷启动(Splash)不自动恢复阅读, 一律回主页;
                                                //   恢复阅读仅限 QuickResume 睡眠唤醒(见下方 else 分支)。
      // [SD 守卫 2026-07-31] 第一个条件 !Storage.ready() 是新加的：没插 SD 卡时一律回主页，
      // 让用户能看到 HomeActivity(而不是卡在恢复阅读的失败路径)，等他点到需要 SD 的功能
      // 再由 Activity::requireSdCard() 弹 "Please insert SD card"。
      // 其余条件：无打开的书 / 上次不是从阅读器睡 / 按住返回键 / 阅读器曾崩溃 / 冷启动 -> 回主页
      activityManager.goHome();
    } else {
      // 否则恢复阅读：先清 openEpubPath 防加载失败死循环，并累加 loadCount 计数
      const auto path = APP_STATE.openEpubPath;                         // 暂存路径
      APP_STATE.openEpubPath = "";                                      // 清空(避免 epub 加载失败反复重启)
      APP_STATE.readerActivityLoadCount++;                              // 加载计数+1(用于检测崩溃)
      APP_STATE.saveToFile();                                           // 存盘
      activityManager.goToReader(path, allowFastInitialReaderRefresh);  // 进阅读器
    }

    if (resume == BootResume::Silent) {
      // [导航栈恢复兜底 2026-09-22] 恢复路由已重建"栈顶活动"(Settings/VRCode/传书页/阅读器…)。
      //   [2026-11-10 更新] launchOverSettings 路由(传书 3/4/5 + 扫码 14/15)已在栈底垫了设置页,
      //   其余路由(replaceActivity/goToSettings)栈仍是空的 —— 本调用对两种情况都安全:
      //   仅当整条返回链上没有 Home 时, 才把合成 Home 插到【链的最底端】(Settings 之下),
      //   返回链 = 子页 → 设置 → Home。详见 ActivityManager::ensureHomeAtStackBottom。
      activityManager.ensureHomeAtStackBottom();
      // 阻塞等到首帧真正画完(refreshDisplay 等 BUSY 引脚)，用户才看得到新活动。
      // 否则开机时 gpio 捕获的边沿会作用到"看不见的主页"上，默认选中项=0 打开最近书。
      activityManager.requestUpdateAndWait();
      // 把此刻按住的键"吸收"为非边沿：两次 gpio.update() 间隔 >5ms 去抖，
      // 让首帧 loop() 的 gpio.update() 看到 state==currentState 而不产生按下事件
      gpio.update();
      delay(10);
      gpio.update();
    }
  }  // if (!showBootLock)

  waitForPowerRelease();           // 离开 setup 前确保电源键已松开
  allowSleepAt = millis() + 2000;  // 开机后 2 秒内禁止睡眠(防误触)

  // ---------------------------------------------------------------------
  // 【兜底 2026-08-15】主循环任务看门狗：防 loop() 偶发卡死导致永久冻结
  //
  // 现象: 偶现启动后停在 "Restoring normal CPU frequency" 后再无日志、串口 CMD 也失效——
  //       本质是 loopTask 在 activityManager.loop()/当前 Activity 的循环里死锁，
  //       再也不返回主循环顶部（CMD 处理在 loop() 顶部，故 CMD 同时失效）。
  //       此前 sdkconfig 虽开了 CONFIG_ESP_TASK_WDT_*，但 CONFIG_ESP_TASK_WDT_INIT=y
  //       只把两个 idle 任务订阅进 TWDT，loopTask 从未被订阅，故卡死时看门狗无感知、
  //       不会触发重启，设备就永久冻死。
  //
  // 对策: enableLoopWDT()（声明于 esp32-hal.h，已由 <Arduino.h> 间接引入）。
  //       作用: 内部 esp_task_wdt_add(loopTaskHandle) 把当前 loopTask 加入 TWDT，
  //             并置 loopTaskWDTEnabled=true；此后框架每轮 loop() 返回都会 esp_task_wdt_reset()。
  //       效果: 正常每轮 loop() 远小于 5s（CONFIG_ESP_TASK_WDT_TIMEOUT_S=5）→ 持续喂狗不触发；
  //             一旦偶发卡死、loop() 不返回 → 5s 后 TWDT panic（CONFIG_ESP_TASK_WDT_PANIC=y）
  //             → 自动重启（CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT=y），并打印回溯直接点名卡死函数。
  // 入参: 无。
  // 返回值: void。
  enableLoopWDT();  // 作用: 把 loopTask 订阅到任务看门狗，作为"卡死自动恢复"的兜底

  // [2026-08-20] 启动即固定 80MHz(ESP32-S3 Wi-Fi/BLE 安全地板): 预编译 framework libs 把
  // CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ
  //   烤死为 240, 项目级 sdkconfig 无法覆盖, 只能运行时钉频。80MHz 是标准档, 启动早期(外设已 init、core1 渲染任务刚起)
  //   切一次 240→80 安全(切频竞态只在切到 10MHz 过低档才触发, 见
  //   HalPowerManager::setPowerSaving)。空闲分支会兜底再钉一次。
  powerManager.setPowerSaving(true);

  // [2026-08-26 OTA 回滚确认] sdkconfig 已开 CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y: OTA 写入的新槽
  //   启动时被 bootloader 标记为 PENDING_VERIFY(待确认); 必须在新固件成功完成初始化后调本函数把当前槽
  //   翻成 VALID, 否则下次复位 bootloader 判定"未确认"会回滚到旧槽(OTA 看似生效、重启即回旧版)。
  //   放在 setup() 末尾的原因: 若各子系统 init 崩溃(最常见 brick 场景)则走不到这里 → 不确认 → 回滚生效,
  //   设备不砖; 只有真正跑完 setup 的固件才会被固化。函数幂等: 当前槽已是 VALID 或 factory 启动时调用为
  //   no-op, 可每次启动安全调用(不影响正常从 factory/已 VALID 槽启动的旧固件)。
  // 签名: esp_ota_mark_app_valid_cancel_rollback(void) -> esp_err_t
  // 返回值: ESP_OK=确认成功; ESP_ERR_OTA_VALIDATE_FAILED=无待确认槽(已 VALID/factory, 无害);
  //         ESP_ERR_NOT_FOUND=otadata 分区缺失(单 app 分区表才会, 当前双 OTA 表不会)。
  const esp_err_t otaMark = esp_ota_mark_app_valid_cancel_rollback();
  LOG_INF("MAIN", "OTA mark valid: %s", esp_err_to_name(otaMark));
}

// =====================================================================
//  loop —— Arduino 主循环，上电后由 FreeRTOS loopTask 反复调用
//  【作用】每轮处理：刷新输入/倾角→串口命令→内存日志→自动睡眠判定→
//          手动睡眠判定→截图组合键→强制刷新→USB 状态变化→跑当前活动
//          →记录循环耗时→省电延时。
//  【入参】无
//  【返回值】无（void）。
//  【关键调用】gpio.update() 刷新按键；activityManager.loop() 跑当前活动；
//             enterDeepSleep() 睡眠；delay()/yield() 省电延时。
//  运行示例：空闲时每轮 ~10ms（delay(10)）；长空闲降频后 delay(50)。
// =====================================================================
// [PWR-SAVE 2026-08-19] 屏幕供电节能: 刷新静止一段时间后断屏供电(避免电压变化致墨水不稳),
//   收到按键/界面切换/电池刷新时主动上电并刷新。
//   实现: 上电在"绘制前"(ActivityManager 预渲染钩子 onPreRender), 推屏钩子 onPanelPush 仅续期空闲计时,
//   loop() 空闲计时器到点则断电。注意: 上电绝不能放在"推屏时"(displayBuffer 内), 因为 screenPowerOn 里的
//   display.begin() 会把帧缓冲 memset 全白, 若在已画完内容之后才上电 → 内容被抹 → 白屏(2026-08-19 VR 白屏复盘)。
//   跨任务(loopTask / render 任务)共享的 g_screenPowered / g_lastActivityMs 一律 std::atomic。
static std::atomic<bool> g_screenPowered{true};         // 面板当前供电状态(默认上电)
static std::atomic<unsigned long> g_lastActivityMs{0};  // 最近一次"推屏/按键"时刻, 用于空闲判定
static std::atomic<bool> g_screenPowerBusy{
    false};  // 屏供电操作互斥(防 loopTask 与 render 任务并发进 begin/deepSleep 把 SSD1680 搞坏)
constexpr unsigned long kScreenIdleOffMs = 5000;  // [2026-10-21] 3000→5000: 无操作 5s 后断屏深睡(有按键/推屏经 g_lastActivityMs 重置计时)。>单次刷新+留余量, 且滤掉连续按压

// 作用: 让 SSD1680 控制器进 Deep Sleep(关电荷泵高压), **保留 GPIO12(panel VDDIO)供电**——不拉低。
//   原因(2026-08-20 复盘): e39p1 导航键 ADC 电阻梯的上拉参考电压实际挂在面板 VDDIO 上(非整板 3.3V);
//   若拉低 GPIO12 切断 VDDIO, 断屏后 GPIO9 再读不到按键分压(raw 恒为 4095) → 按键检测不到 → 永远唤不醒。
//   故"空闲断屏"= 仅控制器深睡(电荷泵关, 面板双稳保持图像), VDDIO 维持供电使按键始终可采样。
// [SPI 高阻优化已移除 2026-08-20] 曾把 6 个 EPD GPIO 设高阻"防反向灌流", 但那是给"GPIO12 拉低、面板
//   完全断电"旧方案设计的; 现方案 VDDIO 持续供电, ESP32 与面板同电压域, 灌流前提已不存在 → 优化无收益。
//   且副作用明确: 断屏期间 BUSY/RST 悬空——BUSY 读值随机会让唤醒时 begin/waitBusy 等到超时(实测唤醒
//   begin 时长在 243ms~960ms 间抖动), RST 悬空可能被噪声扰动。故删掉, 引脚保持 EpdBus 初始化后的驱动状态。

static void screenPowerOff() {
  // [竞态修复 2026-08-20] 幂等 + 互斥: 空闲断屏(loopTask) 与上电(onPreRender/串口) 可能并发触发,
  //   若两任务同时进 display.deepSleep()/begin() 会把 SSD1680 控制器搞乱, 首次唤醒即损坏 →
  //   次轮断屏再上电初始化失败(表现为"按键没反应")。 故: 已断则跳过; 另一任务正在操作则立即放弃本次(由对方完成),
  //   杜绝并发 begin/deepSleep。
  if (!g_screenPowered.load()) return;                         // 已断, 幂等跳过
  if (g_screenPowerBusy.exchange(true)) return;                // 另一任务正在操作, 放弃本次(避免并发)
  const int pwrPin = BoardConfig::ACTIVE.display.powerEnable;  // e39p1 运行时 = GPIO12
  // [竞态修复 v2 2026-11-10] 状态先行: 在执行 deepSleep 之前先置 g_screenPowered=false。
  //   旧序(store 放在 deepSleep 之后)留下 ~100ms 的 TOCTOU 窗口: deepSleep 内含 0x02+waitBusy
  //   (实测 55~100ms), 期间 g_screenPowered 仍为 true —— 此刻按键唤醒的 screenPowerOn 读到
  //   "已上电"直接跳过上电, render/displayBuffer 照常执行 → render 任务的 SPI 命令流
  //   (0x07 退睡/RST/sendConfig/0x10/0x13/0x12) 与本题 deepSleep 的 0x02/0x07/0xA5 在总线上
  //   交错 → GC 波形中途被打断(BB 组前 24 帧白驱已把选中格/文字洗白, 后段黑驱没执行) →
  //   面板残像"全白 + 旧/新选中格残影"(2026-11-10 实机: 5s 断屏瞬间按键必现, 各界面通用)。
  g_screenPowered.store(false);
  display.deepSleep();  // 内含 0x02+waitBusy+0x07/0xA5: 控制器深睡(电荷泵关), VDDIO 仍由 GPIO12 供着
  // 注意: 此处【不】拉低 pwrPin(GPIO12), 保留面板 VDDIO 供电, 使导航键 ADC ladder
  // 参考电压不丢失(否则断屏后按键读不到、无法唤醒)。
  g_screenPowerBusy.store(false);
  LOG_INF("PWR", "screen power OFF (controller deep-sleep, GPIO%d kept HIGH); display frozen", pwrPin);
}

// 作用: 拉高 GPIO12 重新供电 + display.begin() 复位 SSD1680(RST 脉冲+重初始化 SPI+加载波形), 使面板恢复响应刷新。
static void screenPowerOn() {
  // [竞态修复 v2 2026-11-10] 幂等 + 忙等(代替旧版"忙则放弃"): 本函数由 render 任务 onPreRender
  //   与串口命令路径调用; loopTask 的空闲断屏(screenPowerOff)可能与之并发(按键恰好撞上 idle 超时)。
  //   旧版在 busy 被占(或断屏尚在执行、g_screenPowered 还没落地 false)时直接 return 放弃上电 ——
  //   后果是推屏对着"正在被深睡的控制器"继续跑, render 任务与 deepSleep 的两路 SPI 命令交错,
  //   GC 波形中途被打断(2026-11-10 实机: 断屏瞬间按键 → 首次唤醒帧"全白+选中格残影", 各界面通用)。
  //   现改为【等待断屏完成】再上电: deepSleep 常规 55~100ms 释放 busy, 忙等上限 2s 兜底
  //   (内部 waitBusy 有硬超时); 超时宁可不刷本帧, 也绝不与断屏交错推屏。
  //   "每轮 begin 只执行一次"语义不变(上电全程持 busy, 幂等仍由 powered 标志保证)。
  if (g_screenPowered.load()) return;                          // 已上电, 幂等跳过
  unsigned long busyWaitStart = millis();
  while (g_screenPowerBusy.exchange(true)) {
    if (millis() - busyWaitStart > 2000) {
      LOG_INF("PWR", "screenPowerOn: busy wait timeout (%lu ms), skip wake", millis() - busyWaitStart);
      return;  // 极端兜底: 断屏卡死(waitBusy 硬超时量级)时放弃本帧, 不与断屏交错
    }
    delay(2);
  }
  if (g_screenPowered.load()) {  // 防御: 忙等期间被其它路径上电(理论不可达, on 持 busy 才置 true)
    g_screenPowerBusy.store(false);
    return;
  }
  const int pwrPin = BoardConfig::ACTIVE.display.powerEnable;  // e39p1 运行时 = GPIO12
  gpio_hold_dis(static_cast<gpio_num_t>(pwrPin));
  pinMode(pwrPin, OUTPUT);
  digitalWrite(pwrPin, HIGH);  // 拉高 = 上电(与 EpdBus::begin 一致)
  delay(100);                  // 等 LDO/SSD1680 上电稳定(EpdBus::begin 同样延 100ms)
  display.begin(false);        // 重新初始化总线+驱动; 帧缓冲(frameBuffer0)会被 begin 清白, 故必须绘制前调用
  // 【残影修复·不黑闪版 2026-08-19】不再 forceFullClearNext(): 改为保留差分基准 _prevFb。
  //   面板断电只断 GPIO、ESP32 DRAM 仍存活, FreeInkDisplay::begin() 现已改为「仅冷启动才清白 _prevFb」,
  //   故 resume 时 _prevFb 仍 = 断电前最后一帧(与物理面板残留画面一致)。下一次走差分 DU 刷新时,
  //   差分器能正确比对(如旧选中框: 旧帧有框→新帧无框=变化→被擦除), 残影被正常差分抹掉, 且全程不黑闪。
  //   (代价: 跨 Activity 切换现已不再由 ActivityManager 强制 GC 全清——2026-10-14 改为保留 _prevFb 走 LUT_SOFT
  //    差分(不闪); 仅重活 Activity 在各自 onExit 里 ensurePrevFrameBuffer()+forceFullClearNext() 兜住残影。
  //    此处断电 resume 同理不黑闪, 与此切换策略无关。)
  g_screenPowered.store(true);
  g_lastActivityMs.store(millis());
  g_screenPowerBusy.store(false);
  LOG_INF("PWR", "screen power ON (GPIO%d HIGH), display re-inited", pwrPin);
}

// 推屏钩子: GfxRenderer 每次把帧缓冲推到面板前调用。仅续期空闲计时(连续刷新=活跃, 不断电)。
//   这里【不再上电】: 若在此调 screenPowerOn→display.begin 清屏, 会把 render() 刚画进帧缓冲的内容抹掉 → 白屏。
//   上电统一由预渲染钩子 onPreRender 在"绘制之前"完成。
static void onPanelPush() { g_lastActivityMs.store(millis()); }

// 预渲染钩子: ActivityManager 的 render 任务在调用当前 Activity::render() 之前调用(内容尚未绘制)。
//   屏若已断 → 先上电+复位, 之后 render() 再画内容、displayBuffer() 再推屏, 内容不会被 display.begin 清屏抹掉。
static void onPreRender() {
  // [2026-11-16 全局周期黑刷(用户指令) / 2026-11-19 周期 12→20 / 2026-11-23 用户指令 20→30]
  //   每 30 次屏幕刷新操作, 本帧升级为 LUT_GC 全清黑刷一遍(清残影)。
  //   计数点全局唯一且不区分界面: onPreRender 是渲染任务每帧绘制前的统一钩子, 主页/设置/文件浏览器/
  //   阅读器/弹窗等所有界面无差别计入; 静止不刷新不计数(渲染任务空闲挂起, 本钩子不被调用)。
  //   频率可调: 改下方 if 里的字面量 30 即可。
  // 作用: display.forceFullClearNext() —— 置 _forceFullClear + _forceGcNext(FreeInkDisplay.cpp:603),
  //       本次渲染推屏走 LUT_GC 黑闪全清(~880ms), 刷完 _prevFb 差分基准自动重建(与阅读器翻页
  //       pagesUntilFullRefresh 全清同款语义, 无持续破坏)。
  static uint8_t s_opRefreshCount = 0;  // 全局操作计数(深睡唤醒/重启后清零重计, 无害)
  if (++s_opRefreshCount >= 30) {
    s_opRefreshCount = 0;              // 黑刷帧本身归零, 不重复计数
    display.forceFullClearNext();
  }

  if (!g_screenPowered.load()) screenPowerOn();
}

void loop() {
  static unsigned long maxLoopDuration = 0;      // 历史最长循环耗时(用于性能日志)
  const unsigned long loopStartTime = millis();  // 本轮开始时间
  static unsigned long lastMemPrint = 0;         // 上次打印内存信息的时间

  // 短按电源键是否发"电源"事件(取决于设置：短按=睡眠时发电源键)
  gpio.setSharedConfirmPowerShortPressEmitsPower(SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP);
  gpio.update();  // 刷新 GPIO 状态
#ifdef ENABLE_E39P1_TOUCH
  // e39p1_touch 分支: 每帧把 Hynitron rp_buf 喂给 InputManager 触摸状态机。
  //   必须在 gpio.update() 之后: InputManager::update() 每帧开头清一次性触摸边沿,
  //   若先于 gpio.update() 喂, 边沿会被当帧清零导致 tap 漏触发。
  e39p1TouchPoll();
#endif
  halTiltSensor.update(SETTINGS.tiltPageTurn, SETTINGS.orientation,
                       activityManager.isReaderActivity());  // 倾角翻页检测
  halShakeSensor.update(SETTINGS.shakePageTurn,
                        activityManager.isReaderActivity());  // 晃动翻页检测(阅读页才通电)

#ifdef ENABLE_E39P1_TOUCH
  // [2026-11-13 e39p1_touch] 底部提示条"点击合成按键"按活动开关(仅触摸版编译):
  //   非阅读器界面开启(提示词可点 = 对应按键); 阅读器正文关闭。
  //   [2026-11-14 用户拍板] 阅读器正文【不画】Back/Menu/Left/Right 提示词 —— 正文是
  //   整屏排版, 底部 40px 属于正文/状态栏, 画提示条要么遮字要么改变分页(阅读进度漂移)。
  //   因此这里继续关闭点击合成: 否则误触正文底边会被当成按键。正文翻页仍走横滑手势
  //   (ReaderUtils::detectSwipePageTurn) 与物理按键, 菜单走顶部下拉手势。
  //   [2026-11-14 修复] 判据由整栈 isReaderActivity() 改为仅顶层 currentActivityIsReaderBody():
  //   阅读器正文用 startActivityForResult() 拉起 menu / 书签 / 章节选择等子界面时, 正文仍
  //   压在 stackActivities 栈底, 整栈 any_of 恒 true → 这些子界面明明画了提示词却全被关掉
  //   (用户反馈"TXT/EPUB 菜单和内部跳转书签页的提示词点了没反应")。提示条是按【当前画面】
  //   绘制的, 就该按当前画面开关。睡眠记录(lastSleepFromReader)与倾角/晃动翻页三处仍用
  //   整栈 isReaderActivity(), 语义不变。
  //   [2026-11-27 抽取] 判据再由硬编码 isReaderBody 改为画面自声明
  //   currentActivitySuppressesHintBarTaps()(Activity::suppressesHintBarTaps(), 默认
  //   = isReaderActivity() 旧行为不变): TXT 整页"正在索引"界面画了"退出"提示条,
  //   重写放行点击 —— 索引期间点"退出"合成 Back, 可中断构建返回上一级(用户指令)。
  mappedInputManager.setHintBarTapsEnabled(!activityManager.currentActivitySuppressesHintBarTaps());
#endif

  renderer.setFadingFix(SETTINGS.fadingFix);  // 设置灰度残影修复

  // CMD:IMG 延迟解码: 下载线程 return 后(16KB 栈释放)在 loopTask 上下文解码。
  //   根因: 下载线程内解码时其 16KB 栈把 largest 劈到 14KB < JPEGDEC 17.5KB -> alloc failed。
  //   return 后 largest 回升到 ~30KB, loopTask 8KB 栈不从堆分配, JPEGDEC 17.5KB 能 new 出。

  // 每 5 秒打印一次内存信息(若串口可用)：PSRAM 判定 + DRAM 可用/占用/最大连续块，单位 KB。
  //   查内部 DRAM 用 MALLOC_CAP_8BIT，外部 PSRAM 用 MALLOC_CAP_SPIRAM；psramFound() 判定是否挂 PSRAM(无则恒 false)。
  //   KB 用定点一位小数(字节*10/1024)输出，避免 %f 在 newlib-nano 下不可用；largest=最大连续空闲块(决定能否分配 X
  //   字节)。
  if (Serial && millis() - lastMemPrint >= 5000) {
    const uint32_t dramTotal = heap_caps_get_total_size(MALLOC_CAP_8BIT);
    const uint32_t dramFree = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    const uint32_t dramMin = heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT);  // 自启动最小空闲(峰值占用=total-min)
    const uint32_t dramLargest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);  // 最大连续空闲块(分配上限)
    const bool hasPsram = psramFound();
    const uint32_t psramTotal = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    const uint32_t psramFree = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    // 定点一位小数 KB：kb10 = 字节*10/1024；整数位 = kb10/10，小数位 = kb10%10。
    // 必须先对整个字节数做 *10/1024 再拆 /10、%10；直接对原始字节 /10、%10 会大 ~102 倍(此前 bug)。
    auto kb10 = [](uint32_t b) -> uint32_t { return (b * 10u) / 1024u; };
    // [2026-09-30] e39p1 家族: 顺带读回 GPIO16(系统总电源使能, 应为 1=holdPowerRails 已锁存)
    //   与 GPIO15(新设备电源键, active-low: 低电平(GPIO15=0)=按下, 静止态=高(GPIO15=1); 其"电源决策"由
    //   InputManager 经 BoardConfig::ACTIVE.input.power=GPIO15 处理, 这里只是旁观记录原始电平)。
    //   digitalRead 是单次 GPIO 寄存器读(1~2 周期, 无外设事务/无阻塞), 本日志仅每 5s 打一次, 性能可忽略。
    //   非 e39p1 板型 GPIO15/16 语义不同, 置 -1 表示 N/A, 避免误读。
#if FREEINK_DEVICE_E39P1 || FREEINK_DEVICE_E39P1_42
    const int gpio16State = (int)digitalRead(GPIO_NUM_16);
    const int gpio15State = (int)digitalRead(GPIO_NUM_15);
    const int gpio12State = (int)digitalRead(GPIO_NUM_12);  // 屏供电脚真实电平(验证不再拉低, 应恒为 1)
#else
    const int gpio16State = -1;
    const int gpio15State = -1;
    const int gpio12State = -1;
#endif
    LOG_INF("MEM",
            "PSRAM:%s free=%u.%uKB/%u.%uKB  DRAM total=%u.%uKB free=%u.%uKB used=%u.%uKB largest=%u.%uKB "
            "minFree=%u.%uKB  PWR(GPIO%d):%s CPU=%uMHz loopHWM=%u  GPIO16=%d GPIO15=%d GPIO12=%d",
            hasPsram ? "Y" : "N", kb10(psramFree) / 10, kb10(psramFree) % 10, kb10(psramTotal) / 10,
            kb10(psramTotal) % 10, kb10(dramTotal) / 10, kb10(dramTotal) % 10, kb10(dramFree) / 10, kb10(dramFree) % 10,
            kb10(dramTotal - dramFree) / 10, kb10(dramTotal - dramFree) % 10, kb10(dramLargest) / 10,
            kb10(dramLargest) % 10, kb10(dramMin) / 10, kb10(dramMin) % 10, BoardConfig::ACTIVE.display.powerEnable,
            g_screenPowered.load() ? "ON" : "OFF", getCpuFrequencyMhz(),
            (unsigned)uxTaskGetStackHighWaterMark(nullptr), gpio16State, gpio15State, gpio12State);
    // [2026-10-24 UAF 取证] 5s 周期堆完整性哨兵(仅记日志): TXT 阅读器打开损坏文件(GBK 正文+内嵌二进制
    //   垃圾)期间出现 0xa5a5a5a9 use-after-free 双 panic(第一 panic 帧丢失), 需要在崩溃前捕获被踩堆块。
    //   作用: heap_caps_check_integrity_all(print=true) -> bool; 发现损坏时 IDF 就地打印块地址/大小/归属。
    //   loopTask 上下文执行, 其他任务可能并发动堆 → 只记录证据不做处置。
    if (!heap_caps_check_integrity_all(true)) {
      LOG_ERR("MEM", "HEAP CORRUPTION detected by 5s sentry");
    }
    lastMemPrint = millis();
  }

  // [WEB 低堆重启·防循环 2026-09-01] 稳定运行满 5 分钟 -> 重置 Web 低堆重启预算。
  //   放在 loop() 里: 只有系统真正健康跑满窗口才清零; 窗口内再次触发则计数继续累加,
  //   超过 WEB_HEAP_RESTART_MAX 后开机路由退回主页, 保证永不无限重启。
  if (webHeapRestartMagic == WEB_HEAP_RESTART_MAGIC && millis() > WEB_HEAP_RESTART_BUDGET_RESET_MS) {
    webHeapRestartCount = 0;
    webHeapRestartMagic = 0;
    LOG_INF("MAIN", "web low-heap restart budget reset (stable uptime > %us)",
            (unsigned)(WEB_HEAP_RESTART_BUDGET_RESET_MS / 1000));
  }

  // 处理来自串口的命令(用 logSerial，避免弃用警告)
  //   模拟: 收到 "CMD:SCREENSHOT" -> 通过串口回传整帧缓冲(供 PC 抓取屏幕)
  // [2026-10-21 性能修复] 原实现 logSerial.readStringUntil('\n') 用 Arduino Stream 默认超时
  //   (1000ms): 主机命令的 '\n' 稍晚到达时, 这一读会把 loopTask 阻塞整整 1s —— 真机日志铁证:
  //   "New max loop duration: 1002 ms (activity: 1 ms)"(1000ms 超时 + 2ms 开销)。
  //   改为非阻塞逐字节行组装: 每轮 loop 只取【已到达】的字节, 凑齐完整行才处理;
  //   半行留到下一轮, 语义与原来完全一致(仍按 '\n' 分帧, '\r' 丢弃), 但永不再阻塞。
  static String s_serialCmdBuf;
  while (logSerial.available() > 0) {
    const int ch = logSerial.read();  // 作用: 读 1 字节(缓冲空返回 -1, 此处 available>0 必有数据)
    if (ch < 0) break;
    if (ch == '\n') {
      if (s_serialCmdBuf.length() > 0) {
        LOG_DBG(TAG, "cmd:%s", s_serialCmdBuf);
        if (s_serialCmdBuf.startsWith("CMD:")) {
          String cmd = s_serialCmdBuf.substring(4);  // 去掉 "CMD:" 前缀
          cmd.trim();                                // 去空格
          LOG_DBG("[DBG]", "loop logSerial cmd:%s", cmd);
          handleSerialCmd(cmd);  // 分发到统一 CMD 处理函数(2026-08-13 抽出)
        }
        s_serialCmdBuf = "";  // 行处理完, 复位缓冲
      }
    } else if (ch != '\r') {
      s_serialCmdBuf += (char)ch;
      if (s_serialCmdBuf.length() > 256) {
        // 防御: 异常超长(无 '\n' 的垃圾流)时丢弃重来, 避免缓冲无限增长
        s_serialCmdBuf = "";
      }
    }
  }

  // 检测用户活动(任意按键按下/松开/触摸/倾角/活动禁睡) -> 重置休眠计时 + 恢复频率
  static unsigned long lastActivityTime = millis();
  if (gpio.wasAnyPressed() || gpio.wasAnyReleased() || gpio.wasTouchActivity() || halTiltSensor.hadActivity() ||
      halShakeSensor.hadActivity() || activityManager.preventAutoSleep()) {
    lastActivityTime = millis();         // 重置无操作计时
    powerManager.setPowerSaving(false);  // 有活动 -> 恢复正常 CPU 频率
  }

  // 截图组合键：同时按住 电源+下键 -> 截屏(ScreenshotUtil)
  static bool screenshotButtonsReleased = true;
  static bool screenshotComboActive = false;
  if (gpio.isPressed(HalGPIO::BTN_POWER) && gpio.isPressed(HalGPIO::BTN_DOWN)) {
    screenshotComboActive = true;
    if (screenshotButtonsReleased) {
      screenshotButtonsReleased = false;
      {
        RenderLock lock;                           // 加锁独占显示
        std::string shotPath = ScreenshotUtil::takeScreenshot(renderer);  // 截当前屏存 SD, 返回落盘绝对路径
        if (!shotPath.empty()) {
          LOG_INF("SCR", "Screenshot saved to %s", shotPath.c_str());
        }
      }
    }
    return;  // 组合键期间不继续后续逻辑
  }
  if (screenshotComboActive) {
    if (gpio.isPressed(HalGPIO::BTN_POWER)) return;  // 电源仍按住
    if (gpio.wasReleased(HalGPIO::BTN_POWER)) {      // 电源松开 -> 结束组合
      screenshotButtonsReleased = true;
      screenshotComboActive = false;
      return;
    }
    screenshotButtonsReleased = true;
    screenshotComboActive = false;
  }

  // 定时关机(深度睡眠/断电定时器): 无操作满 N 分钟即整机深度睡眠(Power-off Screen 决定关机画面)
  //   0=POWER_OFF_TIMEOUT_DISABLED(Never): 禁用定时关机, 永不自动休眠。
  //   [POWCHECK] 编译期宏: 配了 -DPOWCHECK=1(见 platformio.ini [env:e39p1])时,
  //     定时关机固定 1 分钟, 忽略 NVS/设置页的可调值; 其他 env(未定义 POWCHECK)仍读 SETTINGS 照常可调。
  {
#ifdef POWCHECK
    // 配了 POWCHECK → 固定 1 分钟定时关机(产测/一致性场景用)。
    constexpr uint8_t powerOffMin = 1;
#else
    // 未配 POWCHECK → 读 SETTINGS.powerOffTimeoutMinutes(NVS 持久化, 设置页可改; 无存档默认 5 分钟)。
    const uint8_t powerOffMin = SETTINGS.powerOffTimeoutMinutes;
#endif
    if (powerOffMin != CrossPointSettings::POWER_OFF_TIMEOUT_DISABLED) {
      const unsigned long powerOffMs = static_cast<unsigned long>(powerOffMin) * 60000UL;
      if (millis() - lastActivityTime >= powerOffMs) {
        // 【作用】超时关机前输出诊断: 打印【实际无操作时长】与触发阈值, 便于确认计时是否如预期。
        //   实际无操作时长 = 当前时刻 - 最近一次用户活动时刻(lastActivityTime, 由 line 1629 输入时刷新)。
        //   powerOffMs = powerOffMin * 60000 = 配置的关机阈值; 二者关系: idleMs >= powerOffMs 即触发。
        const unsigned long idleMs = millis() - lastActivityTime;
        LOG_INF("PWR", "Power-off timeout: idle %lu ms (%lu min %lu s) >= limit %u min%s",
                idleMs, idleMs / 60000UL, (idleMs / 1000UL) % 60UL, powerOffMin,
#ifdef POWCHECK
                " (POWCHECK: fixed)"
#else
                ""
#endif
        );
        enterDeepSleep(/*fromTimeout=*/true, /*forPowerOff=*/true);  // 屏断电时由推屏钩子自动上电后再睡
        return;                                                      // 不会到达(已进入深度睡眠)
      }
    }
  }

  // 手动睡眠：开机 2 秒后，长按电源键超过 POWER_OFF_LONG_PRESS_MS(1.5s) 才休眠(只识别长按)
  //   模拟 getPowerButtonHeldTime(): 当前按住毫秒数
  //   长按电源键 = 用户主动关机 -> 走 Power-off Screen(整机断电, 非 QuickResume)
  //   [2026-10-06] 阈值从 1s(POWER_LONG_PRESS_MS) 提到 1.5s(POWER_OFF_LONG_PRESS_MS): GPIO15=active-low(GPIO15=0=按下),
  //     用户要求按住 1.5 秒才关机, 防误触; 开机唤醒校验仍用 1s(POWER_LONG_PRESS_MS) 保持快速唤醒。
  if (millis() >= allowSleepAt && gpio.isPressed(HalGPIO::BTN_POWER) &&
      gpio.getPowerButtonHeldTime() > POWER_OFF_LONG_PRESS_MS) {
    if (gpio.isPressed(HalGPIO::BTN_DOWN)) {
      return;  // 可能正按截图组合键 -> 不睡
    }
    enterDeepSleep(/*fromTimeout=*/false, /*forPowerOff=*/true);  // 屏断电时由推屏钩子自动上电后再睡
    return;                                                       // 不会到达
  }

  // 注:电源键只识别长按,短按不再触发任何全局电源行为(强刷/休眠/唤醒),
  // 故此处原"短按 FORCE_REFRESH"分支已移除。阅读器内由活动自身处理的短按
  // (翻页/脚注)仍按 SETTINGS.shortPwrBtn 走各自逻辑,不受影响。

  // USB 插拔时刷新电池图标(放在睡眠判定之后，避免排进不会被处理的渲染)
  if (gpio.wasUsbStateChanged()) {
    activityManager.requestUpdate();  // 请求重绘
  }

  // [E39P1 2026-08-05] 电池图标周期轮询刷新
  // 根因: E39P1 无 USB 检测脚(isUsbConnected() 恒返 false), 上面 wasUsbStateChanged() 永不触发;
  //       且 e-paper 静屏, 电量档位/充电态变化不会自动上屏, 图标"定格"。
  // 做法: 每 ~5s 轮询一次电量+充电态, 仅在"绘制签名"(三块档位 1/2/3 + 充电标志)变化时才
  //       请求重绘, 避免每次轮询都把整屏闪一遍。重绘时 drawHeader/drawStatusBar 会重新取
  //       getBatteryPercentage()/isBatteryCharging() 并画最新图标。
  // 功耗/性能: 轮询本身只是两次廉价 ADC 读+整数比较, 可忽略; 唯一开销是 requestUpdate() 触发的
  //       整屏 e-paper 刷新(约 400ms+ 且闪一下), 故用"签名变化才刷新" + 档位滞回 + 刷新去抖 三重限流。
  {
    static unsigned long lastBatteryPollMs = 0;
    static uint8_t lastBatterySig = 0xFF;           // 0xFF = 尚未初始化, 首轮必刷新
    static unsigned long lastBatteryRefreshMs = 0;  // 上次真正触发刷新的时刻(去抖用)
    static bool pendingBatteryRefresh =
        false;  // [修复 2026-08-20] 去抖窗口内记住"需刷新", 窗口过后再补刷, 避免吞掉签名变化
    const unsigned long nowMs = millis();
    if (nowMs - lastBatteryPollMs >= 5000) {
      lastBatteryPollMs = nowMs;
      const uint16_t pct = powerManager.getBatteryPercentage();
      const uint16_t mv = powerManager.getBatteryMillivolts();  // [2026-10-30] 低电量判定改用电压(见 kLowBatteryThresholdMv)
      const bool charging = powerManager.isBatteryCharging();
      // [2026-10-26→2026-11-19] 低电量弹窗 latch: 放电(不充电)跌到 kLowBatteryThresholdMv(3.5V,
      //   判定含等于)弹一次; 【只要在充电就复位并撤弹窗】。低电量判定走电压而非百分比, 标定表
      //   改动不会错位。全 env 通用(阈值 constexpr, 无条件编译)。
      //   [2026-11-19 用户需求两点] ① 充电过程不能弹: 弹出分支加 !charging 闸门——充电中电压
      //     读数可能仍低(刚插上充电/充电初期), 旧逻辑会误弹; ② 充电时把已弹出的弹窗自动关掉:
      //     复位条件撤掉原"mv >= 阈值"要求, charging=1 即撤——"在充电"本身意味着电量即将回升,
      //     不必等电压爬回 3.5V(插上充电瞬间 mv 仍 3.4xV 时旧逻辑会留着弹窗最长到电压回升)。
      //   g_lowBatteryTestHold = CMD:LOWBAT 测试保持: 挂起自动复位, 否则 USB 供电(charging=1, mv≈4200)
      //   会在 ≤5s 内把测试弹窗擦掉, 目视根本来不及看(2026-10-26 实测复现)。
      if (!g_lowBatteryTestHold && charging &&
          (g_lowBatteryWarned || g_lowBatteryPopupVisible)) {
        g_lowBatteryWarned = false;
        g_lowBatteryPopupVisible = false;
        activityManager.requestUpdate();  // 重绘去掉弹窗(面板持久, 需一次刷新擦除)
        LOG_INF("BAT", "low-battery warning reset (charging, mv=%.2fV)", mv / 1000.0);
      } else if (!charging && mv <= kLowBatteryThresholdMv && !g_lowBatteryWarned) {
        // !charging 闸门: 充电态一律不弹(复位分支在前已优先撤窗, 两分支对充电态形成"必不弹"闭环)
        g_lowBatteryWarned = true;
        g_lowBatteryPopupVisible = true;
        activityManager.requestUpdate();  // 当前屏立即叠加弹窗
        LOG_INF("BAT", "low-battery warning shown: %.2fV (<= %.2fV)", mv / 1000.0, kLowBatteryThresholdMv / 1000.0);
      }
      // [2026-11-28 回退] 方案3 的低电 PLL 滞回门控块已整体撤回(见 kLowBatteryThresholdMv 同日注释)。
      // 档位带滞回(hysteresis): [2026-11-16] 与 fillBatteryIcon 四格档位边界(3600/3800/4000mV,
      //   BaseTheme/LyraTheme 同规格)一致, 但各边界留 ±20mV 死区, 防止电压恰好卡在边界时
      //   ADC 噪声让档位来回跳 → 反复整屏刷新。
      const uint8_t lastBucket = lastBatterySig & 0x7F;
      uint8_t bucket;
      if (lastBatterySig == 0xFF)
        bucket = (mv >= 4000) ? 4 : (mv >= 3800) ? 3 : (mv >= 3600) ? 2 : 1;  // 首轮无历史档位, 按图标边界直判, 不走滞回
      else if (lastBucket == 1)
        bucket = (mv >= 3620) ? 2 : 1;                    // 升 2 格需越过 3600+20
      else if (lastBucket == 2)
        bucket = (mv >= 3820) ? 3 : (mv < 3580) ? 1 : 2;  // 升 3 需越过 3800+20, 降 1 需跌破 3600-20
      else if (lastBucket == 3)
        bucket = (mv >= 4020) ? 4 : (mv < 3780) ? 2 : 3;  // 升 4 需越过 4000+20, 降 2 需跌破 3800-20
      else
        bucket = (mv < 3980) ? 3 : 4;                     // 降 3 需跌破 4000-20
      const uint8_t sig = static_cast<uint8_t>((charging ? 0x80 : 0x00) | bucket);
      // [修复 2026-08-20] 签名变化一律记录, 并标记待刷新; 充电位翻转(0x80)抖动风险极低用 2s 即时去抖,
      //   电量档位变化仍 15s 去抖防 ADC 噪声振荡。去抖窗口内不再"消费"签名, 改为 pending 等待, 窗口过后再补刷。
      // [2026-11-06 传书页闪屏优化] 首轮轮询(0xFF 哨兵)只登记签名、不刷新: 开机首屏/深睡唤醒重绘
      //   已用最新电量画过图标, 原实现首轮强制 requestUpdate() → baseless 页(手机传书等)白多一次
      //   整屏黑闪, 而内容完全没变(2026-11-06 实测: 进传书页 ~5s 即黑闪一次, 即此来源)。
      if (lastBatterySig == 0xFF) {
        lastBatterySig = sig;
        lastBatteryRefreshMs = nowMs;
        LOG_DBG("BAT", "icon first poll: pct=%u charging=%d (record only, no flash)", pct, charging ? 1 : 0);
      } else if (sig != lastBatterySig) {
        const bool chargingFlipped = (sig & 0x80) != (lastBatterySig & 0x80);
        lastBatterySig = sig;
        pendingBatteryRefresh = true;
        const unsigned long debounceMs = chargingFlipped ? 2000 : 15000;
        if (nowMs - lastBatteryRefreshMs >= debounceMs || lastBatteryRefreshMs == 0) {
          pendingBatteryRefresh = false;
          lastBatteryRefreshMs = nowMs;
          activityManager.requestUpdate();
          LOG_DBG("BAT", "icon refresh: pct=%u charging=%d (requestUpdate)", pct, charging ? 1 : 0);
        }
      } else if (pendingBatteryRefresh && nowMs - lastBatteryRefreshMs >= 15000) {
        // 之前在去抖窗口内发生的变化, 等窗口过了补刷(不再被吞掉)。
        pendingBatteryRefresh = false;
        lastBatteryRefreshMs = nowMs;
        activityManager.requestUpdate();
        LOG_DBG("BAT", "icon refresh(buffered): pct=%u charging=%d (requestUpdate)", pct, charging ? 1 : 0);
      }
    }
  }

  // 跑当前活动的 loop()
  unsigned long activityDuration = 0;
  const unsigned long activityStartTime = millis();
  // [2026-10-26] 低电量弹窗的确认键关闭拦截: 弹窗可见期间, 把 Confirm 的"按下沿→松开沿"整段吞掉,
  //   不让按键泄漏到底层活动(否则 Home 会顺带开书 / 阅读器会顺带触发菜单等)。只吞按下沿不够 ——
  //   不少活动(如 TXT 阅读器弹框)按"释放沿"动作, 释放沿漏下去仍会误触发, 故必须吞到松开为止。
  //   实现要点: gpio.update() 在本轮 loop 顶部(L1609)已刷新边沿, 此处(1860 附近)在
  //   activityManager.loop() 分发之前清边沿, 当前活动本轮就看不到这枚按键。
  {
    static bool s_swallowConfirmUntilRelease = false;
    if (g_lowBatteryPopupVisible && !s_swallowConfirmUntilRelease &&
        mappedInputManager.wasPressed(MappedInputManager::Button::Confirm)) {
      g_lowBatteryPopupVisible = false;
      g_lowBatteryTestHold = false;     // 测试保持一并解除, 恢复正常 latch(下次放电跌破仍会再弹)
      activityManager.requestUpdate();  // 重绘当前界面(不含弹窗), 擦掉面板上的弹窗
      s_swallowConfirmUntilRelease = true;
      LOG_INF("BAT", "low-battery popup dismissed by Confirm key");
    }
    if (s_swallowConfirmUntilRelease) {
      gpio.clearInputEdges();  // 持续吞边沿(含松开沿)直到确认键松开; 只清一次性边沿, 不动电平态
      if (!mappedInputManager.isPressed(MappedInputManager::Button::Confirm)) {
        s_swallowConfirmUntilRelease = false;
      }
    }
  }
  // LOG_DBG("DIAG", "before activityManager.loop()");  // [DIAG] 冻结定位: 进入/离开 loop 打点
  activityManager.loop();  // 屏断电时仍运行(界面切换/输入照常处理); 真正推屏由 GfxRenderer 钩子自动上电
  // LOG_DBG("DIAG", "after activityManager.loop()");
  activityDuration = millis() - activityStartTime;

  // [PWR-SAVE] 任意按键 → 续期空闲计时; 若屏已断则请求重绘。放在 activityManager.loop() 之后,
  //   避免 wasAnyPressed 消费掉活动本要用的按键边沿。上电由渲染任务预渲染钩子 onPreRender 单一路径完成。
  // [根因修复 2026-08-20] InputManager::update() 的去抖机制: 状态在 NONE↔按键 间变化时【每次都重置】
  //   去抖计时器(lastDebounceTime), 只有状态稳定超过 DEBOUNCE_DELAY 后才 applyStateChange 登记
  //   pressedEvents/currentState。短按(按下→松开整个周期 < 一个 loop 周期)会因状态来回抖动使计时器
  //   永不超时 → 边沿/电平【全都不登记】 → wasAnyPressed()/isPressed() 均为 false → 唤醒块空转。
  //   而 [ADC] PRESS 日志是 getState() 里的原始分类打印(无去抖), 故"日志看得到按键、屏却唤不醒"
  //   (实测 240MHz 同样失败, 与 CPU 频率无关; 160MHz 那次成功纯属按得够长跨过了 loop 周期)。
  //   修复: 断屏时【绕过 InputManager】, 直读导航 ADC 原始电平 + 电源键 GPIO 电平判定唤醒——
  //   任何一轮 loop 落在按住期间即可唤醒, 与去抖完全无关。
  if (!g_screenPowered.load()) {
    bool anyKeyRaw = false;
    const int8_t navAdc = BoardConfig::ACTIVE.input.adcPin;  // e39p1 = GPIO9(ADC1_CH8, 电阻梯)
    if (navAdc >= 0) {
      const int raw = analogRead(navAdc);  // 松开≈4095(ladder 上拉); 按下=分压实测 415(Up)~3050(Right)
      anyKeyRaw = (raw < 3500);            // 阈值 3500: 远低于松开值、高于最高分压, 抗噪余量大
    }
    if (!anyKeyRaw && BoardConfig::ACTIVE.input.power >= 0) {  // e39p1 = GPIO15(新设备电源键, active-low: 按下=低电平(GPIO15=0))
      const int lvl = digitalRead(BoardConfig::ACTIVE.input.power);
      anyKeyRaw = BoardConfig::ACTIVE.input.powerActiveHigh ? (lvl == HIGH) : (lvl == LOW);
    }
    if (anyKeyRaw) {
      g_lastActivityMs.store(millis());
      activityManager.requestUpdate();  // 渲染任务 onPreRender 会先上电再绘制当前帧 → 屏亮起
    }
  } else {
    // 屏亮时: 沿用去抖后的边沿/电平判定, 仅续期空闲计时(正常按键处理由 Activity 完成)。
    const bool keyEdge = mappedInputManager.wasAnyPressed();
    const bool keyHeld = mappedInputManager.isPressed(MappedInputManager::Button::Confirm) ||
                         mappedInputManager.isPressed(MappedInputManager::Button::Back) ||
                         mappedInputManager.isPressed(MappedInputManager::Button::Up) ||
                         mappedInputManager.isPressed(MappedInputManager::Button::Down) ||
                         mappedInputManager.isPressed(MappedInputManager::Button::Left) ||
                         mappedInputManager.isPressed(MappedInputManager::Button::Right) ||
                         mappedInputManager.isPressed(MappedInputManager::Button::Power);
    if (keyEdge || keyHeld) {
      g_lastActivityMs.store(millis());
    }
  }

  // [PWR-SAVE] 空闲计时到点 → 断屏供电。仅当仍上电、且距上次推屏/按键已超 kScreenIdleOffMs(滤掉连续按压)。
  //   连续按键/刷新期间 g_lastActivityMs 被持续刷新 → 永不到点 → 不会在按压中反复断上电(满足需求#3)。
  // [2026-09-09] 渲染期间不冻结: 长渲染(如 PDF 首页全解可达 36s+)期间 g_lastActivityMs 不被刷新,
  //   3s 空闲计时会在 decode 完成前触发 power OFF(frozen) → 用户看不到本帧。isRendering() 为真时跳过,
  //   渲染结束(本帧已 displayBuffer)+ 置 false 后, 下一个空闲周期再正常冻结(即"渲染→显示→冻结")。
  // [2026-11-02 U 盘修复] preventAutoSleep()==true 的独占式活动(U 盘模式等)期间【不断屏】:
  //   ① U 盘等待界面 5s 熄灭会让用户以为卡死; ② 实测两次进 U 盘后 ~6s 都正好撞上空闲断屏点位,
  //   第一次控制器深睡(灭屏 bug 本身), 第二次同点位直接整机重启(崩溃, panic 输出因 CDC 重枚举窗口丢失)。
  //   屏灭/唤醒与 U 盘会话窗口重叠是高度嫌疑的崩溃诱因, 这里整体关掉该窗口。
  //   preventAutoSleep 同时也是系统深睡的闸门(loop() 自动睡眠判定 main.cpp:1882), 语义一致。
  // [2026-11-09 黑基准差分保护] 黑基模式会话期间【禁用】空闲断屏: 断屏(0x07/0xA5)后下一次
  //   推屏必走 screenPowerOn → display.begin() 的 RST 脉冲, 把控制器 0x10 黑基准打回不确定态
  //   —— 黑基模式却持续跳过 0x10 写入, 后续帧全拿垃圾基准做差分(传书页"连接中→连接成功"
  //   浅字+残影 / GC 闪屏乱码状的实机根因)。黑基会话内保持 warm park(0x02 关泵, 控制器醒着,
  //   与普通两帧之间的驻车态功耗几乎相同, 深睡只多省控制器逻辑电流 ~1-2mA) → 推屏恒走
  //   快速唤醒无 RST, 黑基准永久有效, 所有推屏 = EPUB 同款 DU 差分无闪。退出黑基
  //   (setBlackBaseMode(false))后本门控自动恢复原断屏行为。即使本门控被绕过(USB/OTA/
  //   CMD:SCREENON 等异常 RST), FreeInkDisplay 黑基分支的 _panelResetPending 重建安全网
  //   仍会兜底(2026-11-09)。
  // [2026-11-10 实验证实 + 永久化] -DSCREEN_IDLE_OFF_DISABLE 实验屏蔽后"冻结后切换全白+两格"
  //   问题消失 → 根因锁定 0x07/0xA5 深睡/唤醒重建周期(唤醒 RST 打乱控制器状态, 建立 GC 波形
  //   受损)。FLASH_SOFT_DU 构建自此【永久禁用 5s 空闲自动断屏】: 控制器只 warm park(0x02 关泵
  //   驻车, 控制器醒着、0x10 黑台账/RAM 完整保留), 后续刷新走快速差分 DU, 无唤醒 RST、无每次
  //   880ms 建立 GC。其它构建可用 -DSCREEN_IDLE_OFF_DISABLE 手动屏蔽(诊断用)。
  //   串口 CMD:SCREENOFF / CMD:SCREENON 手动命令与整机 enterDeepSleep 不受影响。
  //   注: 原 blackBaseBlocksIdleOff 分支(黑基会话期禁断屏)随禁用整体作废, 一并移除。
#if defined(FLASH_SOFT_DU) || defined(SCREEN_IDLE_OFF_DISABLE)
  // 空闲自动断屏已禁用(见上注释): g_lastActivityMs 仍由 onPanelPush/按键正常续期, 无引用。
#else
  const bool blackBaseBlocksIdleOff = display.isBlackBaseMode();
  if (g_screenPowered.load() && !activityManager.isRendering() && !activityManager.preventAutoSleep() &&
      !blackBaseBlocksIdleOff &&
      (millis() - g_lastActivityMs.load() >= kScreenIdleOffMs)) {
    screenPowerOff();
  }
#endif

  // [Wi-Fi 延迟关闭] 每轮检查 Wi-Fi 延迟关闭计时：宽限期内若没有新连网请求(wifiRequestActive 撤销),
  //   到期则真正 WiFi.mode(WIFI_OFF) 归还低功耗; 否则 Wi-Fi 保持开启, 避免"退出→秒级再进入"反复开关。
  wifiKeepAliveTick();

  // 记录最长循环耗时(>50ms 才打日志，过滤噪声)
  const unsigned long loopDuration = millis() - loopStartTime;
  if (loopDuration > maxLoopDuration) {
    maxLoopDuration = loopDuration;
    if (maxLoopDuration > 50) {
      LOG_DBG("LOOP", "New max loop duration: %lu ms (activity: %lu ms)", maxLoopDuration, activityDuration);
    }
  }

  // 循环末尾延时省电：活动请求 skipLoopDelay(如跑 web server) 时用 yield() 立即返回；
  // 否则用 delay。CPU 频率由 HalPowerManager::setPowerSaving 运行时钉在 kTargetCpuMhz(240MHz)。
  // [修复 2026-08-20] 屏已断电时用 delay(10) 而非 delay(50): 断屏唤醒靠直读导航 ADC 原始电平(见上方唤醒块),
  //   采样密度=loop 周期; 50ms 周期下短于 50ms 的轻触会整体落在 delay 窗口内被错过,
  //   10ms 周期保证 ≥20ms 的按键必被至少一轮采样捕获。
  if (activityManager.skipLoopDelay()) {
    powerManager.setPowerSaving(false);  // 跳延时期间保持全性能
    yield();                             // 让出 FreeRTOS 时间片，立即返回
  } else {
    if (!g_screenPowered.load()) {
      delay(10);  // 断屏值守: 高密度采样导航 ADC, 保按键唤醒可靠
    } else if (millis() - lastActivityTime >= HalPowerManager::IDLE_POWER_SAVING_MS) {
      powerManager.setPowerSaving(true);  // 长时间空闲 -> 记低功耗标志(频率已固定, 仅簿记语义)
      delay(50);                          // 屏亮空闲: 省电延时(断屏后由值守分支接管)
    } else {
      delay(10);  // 短延时，兼顾响应与省电
    }
  }
}
// [2026-08-20] 电池样本钩子: HalPowerManager 每 2s 调 batLogRecord() 累积样本。
//   原配套的 CMD:BATSTART/BATSTOP/BATDUMP 控制入口已删除([2026-11-23 精简串口 CMD]),
//   g_batLogOn 恒为 false → batLogRecord() 恒 early-return, 不再累积。
//   函数体保留: HalPowerManager.cpp:15 以 extern 声明调用它, 链接契约不可断。
static bool g_batLogOn = false;
static String g_batLogBuf;
static const uint32_t kBatLogMaxBytes = 3500;  // NVS String 单键安全上限(约 290 条@12B)

// 【作用】记录一条电池样本(供 HalPowerManager 的 BAT 日志每 2s 调用)。仅采集开启时累积, 满了停采防 NVS 溢出。
// 【入参】v —— 电池电压(V); pct —— raw 百分比; g13 —— digitalRead(13) 原始电平(0/1)。
// 【注意】采集开关入口(原 CMD:BATSTART)已删, g_batLogOn 恒 false, 本函数现恒 no-op(见上方注释)。
void batLogRecord(float v, uint16_t pct, int g13) {
  if (!g_batLogOn) return;
  if (g_batLogBuf.length() >= kBatLogMaxBytes) return;
  g_batLogBuf += String(v, 2) + "," + String(pct) + "," + String(g13) + "\n";
}

// 【作用】统一处理来自串口的 CMD 指令(已剥离 "CMD:" 前缀的命令词)。
//        由 loop() 在收到 "CMD:xxx" 行后调用,只负责"识别并执行",不含串口读行逻辑。
//        新增 CMD 指令时,在本函数内加 else if 分支即可(末尾已含 WSCMD 示例)。
// 【入参】cmd —— 已剥离 "CMD:" 前缀并 trim 的命令字符串(如 "SCREENSHOT"、"IMG"、"WSCMD hello")。
// 【返回值】无。
static void handleSerialCmd(const String& cmd) {
  if (cmd == "SCREENSHOT") {
    // 先强制把"当前活动"同步渲染进 frameBuffer,再抓屏。
    // 原因: 主 loop() 先在此处理串口命令(读 frameBuffer),而真正的渲染由独立核心的
    // 渲染任务在 activityManager.loop()(line 859)触发后才进行。若此刻 frameBuffer 还是
    // 上一帧(甚至首屏 GC 全清后的白屏),直接抓就会得到空白 PNG。
    // requestUpdateAndWait() 是官方同步渲染接口(见 ActivityManager.h:115),它会:
    //   1) 通知渲染任务渲染 currentActivity;2) 阻塞本任务直到渲染完成。
    // 调用前提安全: 当前在 loop() 主任务内,不是渲染任务、也未持有 RenderLock(断言通过)。
    // 修复后诊断非白字节若 >0 即证明是时序竞争;若仍 =0 则说明当前活动本身渲染出白屏(另一类 bug)。
    activityManager.requestUpdateAndWait();
    const uint32_t bufferSize = display.getBufferSize();  // 帧字节数
    uint8_t* bufDisp = display.getFrameBuffer();          // 显示层帧指针
    uint8_t* bufRend = renderer.getFrameBuffer();         // 渲染层帧指针(与 SD 截图路径同源)
    // 诊断: 统计两块缓冲里"非白(非 0xFF)"字节数,用于判断抓到的是否为空白帧
    uint32_t nonWhiteDisp = 0, nonWhiteRend = 0;
    if (bufDisp)
      for (uint32_t i = 0; i < bufferSize; ++i)
        if (bufDisp[i] != 0xFF) ++nonWhiteDisp;
    if (bufRend)
      for (uint32_t i = 0; i < bufferSize; ++i)
        if (bufRend[i] != 0xFF) ++nonWhiteRend;
    // 协议: SCREENSHOT_START:<size>:<显示层非白>:<渲染层非白>
    // [2026-09-04] 这行【绝不能注释】: PC 端 screen.py 靠它拿到帧字节数并定位裸帧起始边界。
    //   注释后 read_until_line(ser,"SCREENSHOT_START:") 必然 30s 超时 -> grab() 重试 3 次,
    //   于是设备白吐 3 份 52992 字节裸帧(约 159KB 二进制)却一张图都存不下来 —— 这就是
    //   "串口监视器 log 里刷一大堆乱码"的来源(乱码不是脚本打印的, 是这些裸帧被当文本显示)。
    logSerial.printf("SCREENSHOT_START:%u:%u:%u\n", bufferSize, nonWhiteDisp, nonWhiteRend);
    // 抓屏源: 优先用渲染层缓冲(与 SD 截图同源,最能代表当前屏幕内容)
    uint8_t* buf = bufRend ? bufRend : bufDisp;
    // 关键修复: 全局 logSetTxTimeoutMs(1)(见 main.cpp:467 "别改")会让单次
    // write() 只等 1ms,52992 字节装不进 USB CDC 的 TX 环就被直接丢弃,导致 PC 端
    // "帧存读取不完整"。这里临时放宽 TX 超时,分块发送并让出 CPU,保证整帧真正发完,
    // 发完立刻恢复 1ms 超时(不影响其它日志打印)。
    logSetTxTimeoutMs(10000);  // 临时放宽 TX 超时(10s 兜底)
    const size_t kChunk = 1024;
    for (size_t off = 0; off < bufferSize; off += kChunk) {
      size_t n = (off + kChunk <= bufferSize) ? kChunk : (bufferSize - off);
      logSerial.write(buf + off, n);  // 阻塞至本批进入 TX
      yield();                        // 让出 CPU:USB 任务发送 + 喂看门狗
    }
    logSetTxTimeoutMs(1);           // 恢复原来的 1ms 超时(关键,别改)
    logSerial.printf("SCREENSHOT_END\n");  // 通知结束
  } else if (cmd == "SCREENSHOT_HEX") {
    // [2026-09-04 用户要求] 与 CMD:SCREENSHOT 抓的是同一帧, 区别只在【回传编码】:
    //   裸帧用 ASCII 十六进制文本回传, 串口监视器里看到的是 "FF00F1..." 可读文本,
    //   而不是一屏不可读的二进制乱码(裸帧与设备日志共用同一个 USB CDC 通道, 无法在
    //   PC 侧屏蔽)。代价: 数据量翻倍(52992B -> 105984 字符 + 换行), 115200bps 下约
    //   9~10s(二进制约 5s)。原 CMD:SCREENSHOT 二进制路径【保持原样】, 追速度就继续用它。
    // 协议: SCREENSHOT_HEX_START:<size>:<显示层非白>:<渲染层非白>\n
    //       + ceil(size/kHexRowBytes) 行(每行 kHexRowBytes 字节 -> 2 倍 hex 字符 + '\n')
    //       + SCREENSHOT_END\n
    // 注意: kHexRowBytes 必须与 PC 端 screen.py 的 kHexRowBytes 一致, 否则行数算错、
    //       read_exact 收不满 -> 超时。
    activityManager.requestUpdateAndWait();
    const uint32_t bufferSize = display.getBufferSize();  // 帧字节数
    uint8_t* bufDisp = display.getFrameBuffer();          // 显示层帧指针
    uint8_t* bufRend = renderer.getFrameBuffer();         // 渲染层帧指针(与 SD 截图路径同源)
    uint32_t nonWhiteDisp = 0, nonWhiteRend = 0;
    if (bufDisp)
      for (uint32_t i = 0; i < bufferSize; ++i)
        if (bufDisp[i] != 0xFF) ++nonWhiteDisp;
    if (bufRend)
      for (uint32_t i = 0; i < bufferSize; ++i)
        if (bufRend[i] != 0xFF) ++nonWhiteRend;
    uint8_t* buf = bufRend ? bufRend : bufDisp;  // 抓屏源: 优先渲染层
    if (!buf) {
      logSerial.printf("SCREENSHOT_ERR:null ptr (disp=%p rend=%p)\n", bufDisp, bufRend);
    } else {
      logSetTxTimeoutMs(10000);  // 临时放宽 TX 超时(10s 兜底)
      logSerial.printf("SCREENSHOT_HEX_START:%u:%u:%u\n", bufferSize, nonWhiteDisp, nonWhiteRend);
      static const char kHexDigits[] = "0123456789ABCDEF";
      constexpr size_t kHexRowBytes = 64;  // 每行 64 字节 -> 128 hex 字符(与 PC 端约定, 别单改)
      char row[kHexRowBytes * 2 + 1];      // 栈上 129 字节: 128 hex 字符 + '\n'
      for (size_t off = 0; off < bufferSize; off += kHexRowBytes) {
        const size_t n = (off + kHexRowBytes <= bufferSize) ? kHexRowBytes : (bufferSize - off);
        for (size_t i = 0; i < n; ++i) {
          const uint8_t b = buf[off + i];
          row[i * 2] = kHexDigits[(b >> 4) & 0x0F];  // 高 4 位
          row[i * 2 + 1] = kHexDigits[b & 0x0F];     // 低 4 位
        }
        row[n * 2] = '\n';
        // 作用: Print::write(const uint8_t* buffer, size_t size) 把本行(2n+1 字节)推进 TX 环。
        logSerial.write(reinterpret_cast<const uint8_t*>(row), n * 2 + 1);
        yield();  // 让出 CPU: USB 任务发送 + 喂看门狗
      }
      logSetTxTimeoutMs(1);           // 恢复原来的 1ms 超时(关键, 别改)
      logSerial.printf("SCREENSHOT_END\n");  // 通知结束
    }
  } else if (cmd == "SCREENSHOT_DIFF") {
    // [诊断 2026-08-04] 差分抓屏: 先同步渲染,再依次把「当前帧」与「差分基线帧(_prevFb)」
    // 经串口发回。PC 端把两帧做 XOR 得到"驱动本应改变的全帧差集",再结合 Ssd1680 打印的
    // fbColumn 窗口,即可判断: 窗口是否漏覆盖了某段旧高亮 -> 物理屏残留白影。
    // 协议: SCREENSHOT_DIFF_START:<size> + <当前帧 raw> + DIFF_MID + <基线帧 raw> + SCREENSHOT_END
    activityManager.requestUpdateAndWait();
    const uint32_t bufferSize = display.getBufferSize();
    uint8_t* bufCur = renderer.getFrameBuffer();      // 当前帧(与 SD 截图同源)
    uint8_t* bufPrev = display.getPrevFrameBuffer();  // 差分基线帧(_prevFb)
    if (!bufCur || !bufPrev) {
      logSerial.printf("SCREENSHOT_ERR:null ptr (cur=%p prev=%p)\n", bufCur, bufPrev);
    } else {
      logSerial.printf("SCREENSHOT_DIFF_START:%u\n", bufferSize);
      logSetTxTimeoutMs(10000);
      auto sendChunked = [&](uint8_t* p) {
        for (size_t off = 0; off < bufferSize; off += 1024) {
          size_t n = (off + 1024 <= bufferSize) ? 1024 : (bufferSize - off);
          logSerial.write(p + off, n);
          yield();
        }
      };
      sendChunked(bufCur);             // ① 当前帧
      logSerial.printf("DIFF_MID\n");  // 分隔符
      sendChunked(bufPrev);            // ② 基线帧(_prevFb)
      logSetTxTimeoutMs(1);
      logSerial.printf("SCREENSHOT_END\n");
    }
  } else if (cmd == "SER") {  // CMD:SER 80:45:6B:49:A6:74
    LOG_DBG(TAG, "SER:%s", DeviceUtils::getSerialNumber());
  } else if (cmd == "SCREENOFF") {  // CMD:SCREENOFF —— 手动断屏供电(调试/验证电源脚 GPIO12 用)
    screenPowerOff();
  } else if (cmd == "SCREENON") {  // CMD:SCREENON —— 手动上电并重绘(调试/验证电源脚 GPIO12 用)
    screenPowerOn();
    activityManager.requestUpdate();                    // 请求当前活动重绘, 让屏恢复显示当前帧
  } else if (cmd == "LUTEXP") {  // CMD:LUTEXP —— UC8279 波形实验矩阵(白刷波形单变量实证, 见 2026-10-22 全黑事故)
    // 【作用】在屏上建立标准测试画面(白底 + 黑色坐标网格[每 64px 一格] + 居中 "LUT EXP" 文字), 然后跑实验矩阵
    //         (项数 = Uc8279Driver.cpp 的 kLutExpCount, 当前 12 项; 每项: 补丁 LUT 全清 →
    //         5s 观察窗 → LUT_SOFT 白闪恢复刷)。串口逐项打印实验号/标签/WW 组 49B hex。
    //         【屏上序号】套件每档刷新前会把当前实验序号(大字)画进帧缓冲中央偏下, 与串口
    //         [LUTEXP] === EXP#N 一一对应, 用户无需对照 log 即可知道屏上当前是第几号。
    //         用户在观察窗内目视/拍照, 与串口 log 对应。
    // 【入参】无。【返回值】无。阻塞约 80s; 期间【不要按键】(避免渲染任务并发推屏撞 SPI)。
    // 【前置】设备停在主页(白底界面)即可; 实验用专用测试画面, 不依赖当前活动内容。
    renderer.forceFullClearNext();  // 先 GC 全清建立干净基准(清掉任意旧画面/残影)
    renderer.clearScreen();
    // [2026-10-27 选项B] 黑参照测试图: 白底 + 黑色坐标网格(每 64px 一条 1px 细线)。
    //   套件强制旧帧 RAM=全白 → 白格=WW(白→白, 被白驱相位推过冲会闪), 黑线=WB(白→黑, 不闪)。
    //   之前"白底+两条黑条"图 95% 纯白、无黑邻域参照, 故 5 档白驱看着都一样。换成网格后,
    //   大片白格在黑线衬托下, 不同白驱帧数的过冲闪强度差将清晰可辨(用于证伪"调白驱无用")。
    const int gw = renderer.getScreenWidth();
    const int gh = renderer.getScreenHeight();
    const int kGridStep = 64;
    for (int gx = 0; gx < gw; gx += kGridStep) {
      renderer.fillRect(gx, 0, 1, gh, true);                                  // 竖线(黑)
    }
    for (int gy = 0; gy < gh; gy += kGridStep) {
      renderer.fillRect(0, gy, gw, 1, true);                                  // 横线(黑)
    }
    renderer.drawCenteredText(UI_12_FONT_ID, renderer.getScreenHeight() / 2 - 18,
                              "LUT EXP", true);                                // 居中标记文字
    renderer.displayBuffer();   // 测试画面上屏(GC 全清, 因已置 forceFullClearNext)
    // [2026-10-27] 项数/时长不再硬编码进文案(上次写死"3 项/~40s"与套件实际 7 项/~81s 脱节):
    //   套件规模以 Uc8279Driver.cpp 的 kLutExperiments[] 为准, 这里只提示时长量级。
    logSerial.printf("LUTEXP start: suite running (~140s), DO NOT press keys\n");
    display.runLutExperimentSuite();  // 实验矩阵(内部逐项 GC 恢复, 结束时面板处于确定态)
    // 恢复 facade 差分一致性: 实验绕过了 displayBuffer/_prevFb, 用一次正常 GC 全清收尾
    renderer.forceFullClearNext();
    renderer.clearScreen();
    renderer.drawCenteredText(UI_12_FONT_ID, renderer.getScreenHeight() / 2 - 18,
                              "LUTEXP DONE", true);
    renderer.displayBuffer();
    logSerial.printf("LUTEXP done. Send CMD:KEY confirm (or press any key) within 1 min to reset power timer.\n");
  } else if (cmd == "KEY" || cmd.startsWith("KEY ")) {  // CMD:KEY <left|right|up|down|confirm|back|power>
    // 【作用】串口远程按键注入: 把一次"按下 -> 保持 3 轮 -> 松开"合成进 HAL 输入层,
    //         让 PC 端脚本(Desktop/screen.py 的 --key)能像真人按键一样驱动界面,
    //         用于无人值守地翻页/选中/确认, 配合 CMD:SCREENSHOT 做自动化截图回归。
    // 【入参】命令词后跟一个按键名(大小写均可), 取值见下方 KEY_NAMES 表(下标即 BTN_* 索引)。
    //         两套写法都接受, 方便手敲: 短名 b/c/l/r/u/d/p(脚本默认发这个) 与全称 back/confirm/...
    //         省略参数(裸 "KEY")时回显用法, 便于手工排查。
    // 【返回值】无。执行结果经串口回显 KEY_OK:<name> 或 KEY_ERR:<原因>。
    //
    // 实现要点:
    //   1) 这里只做"排入队列", 不阻塞、不延时 —— 真正的边沿由 HalGPIO::update() 在随后
    //      几轮主 loop 里播出(主 loop 每轮开头调 gpio.update(), 末尾调 activityManager.loop(),
    //      故注入的键必在下一轮被当前 Activity 看到)。
    //   2) 注入前先续期屏幕空闲计时(g_lastActivityMs), 否则屏处于断电节能状态时
    //      按键虽被处理却不重绘, 表现为"发了键却没反应"。
    // 两套按键名互为别名, 下标即 HalGPIO 的 BTN_* 索引(0=back 1=confirm 2=left 3=right 4=up 5=down 6=power)。
    // 先查短名(脚本默认), 未命中再查全称(手敲友好); 回显一律用短名, 与 PC 端 screen.py 的 KEY_NAMES 对齐。
    static const char* const KEY_SHORT[] = {"b", "c", "l", "r", "u", "d", "p"};
    static const char* const KEY_NAMES[] = {"back", "confirm", "left", "right", "up", "down", "power"};
    static const int KEY_COUNT = 7;
    String keyArg = (cmd.length() > 3) ? cmd.substring(4) : String();
    keyArg.trim();
    keyArg.toLowerCase();
    if (keyArg.length() == 0) {  // 裸 CMD:KEY —— 回显用法
      logSerial.printf("KEY_ERR:usage CMD:KEY <b|c|l|r|u|d|p> [count]\n");
    } else {
      // [2026-10-21] 支持可选次数: "CMD:KEY r 6" = 连按右键 6 次; 省略次数默认 1 次。
      //   次数交给 HalGPIO::injectButton 的 repeatCount 参数: 状态机播完一次后会自动重按剩余次数,
      //   避免 main 里同步连调被"上一次未播完"的 busy 丢弃(详见 HalGPIO.cpp advanceSyntheticKey)。
      const int sp = keyArg.indexOf(' ');
      String keyName = (sp < 0) ? keyArg : keyArg.substring(0, sp);
      String cntArg  = (sp < 0) ? String() : keyArg.substring(sp + 1);
      keyName.trim();
      cntArg.trim();
      uint8_t repeat = 1;
      bool badCount = false;
      if (cntArg.length() > 0) {
        const long parsed = cntArg.toInt();
        if (parsed <= 0 || parsed > 255) {  // 255 = uint8_t 上限, 防止溢出
          logSerial.printf("KEY_ERR:bad count '%s' (1..255)\n", cntArg.c_str());
          badCount = true;
        } else {
          repeat = static_cast<uint8_t>(parsed);
        }
      }
      int idx = -1;
      if (!badCount) {
        for (int i = 0; i < KEY_COUNT; ++i) {
          if (keyName == KEY_SHORT[i]) {
            idx = i;
            break;
          }
        }
        if (idx < 0) {  // 短名没命中再试全称, 两套并存不冲突
          for (int i = 0; i < KEY_COUNT; ++i) {
            if (keyName == KEY_NAMES[i]) {
              idx = i;
              break;
            }
          }
        }
      }
      if (badCount) {
        // 已在上面回显错误, 跳过注入
      } else if (idx < 0) {
        logSerial.printf("KEY_ERR:unknown key '%s'\n", keyName.c_str());
      } else if (!gpio.injectButton(static_cast<uint8_t>(idx), repeat)) {
        // 上一次注入尚未播完: 提示调用方放慢节奏(连发被丢弃是有意设计, 防两键混成组合键)
        logSerial.printf("KEY_ERR:busy, previous key still playing\n");
      } else {
        g_lastActivityMs.store(millis());  // 续期屏幕空闲计时(屏休眠时也能唤醒重绘)
        logSerial.printf("KEY_OK:%s x%u\n", KEY_SHORT[idx], repeat);
      }
    }
  } else if (cmd == "KEYHOLD" || cmd.startsWith("KEYHOLD ")) {  // CMD:KEYHOLD confirm 600<left|right|...> <ms>
    // 【作用】串口"长按"注入: 按下指定键并保持 ms 毫秒后松开, 且按住时长计入 getHeldTime(),
    //         使上层能识别为长按(如 TXT 阅读器长按确认键加书签)。screen.py --hold 走这条。
    // 【入参】命令词后跟"按键名 + 空格 + 毫秒数", 如 "KEYHOLD c 600"。按键名同 CMD:KEY(短名/全称)。
    // 【返回值】无。结果经串口回显 KEY_OK:<name> / KEY_ERR:...。
    static const char* const KEY_SHORT[] = {"b", "c", "l", "r", "u", "d", "p"};
    static const char* const KEY_NAMES[] = {"back", "confirm", "left", "right", "up", "down", "power"};
    static const int KEY_COUNT = 7;
    String arg = (cmd.length() > 8) ? cmd.substring(8) : String();  // "CMD:KEYHOLD " 前缀共 8 字符
    arg.trim();
    const int sp = arg.indexOf(' ');
    String keyArg = (sp < 0) ? arg : arg.substring(0, sp);
    String msArg = (sp < 0) ? String() : arg.substring(sp + 1);
    keyArg.trim();
    msArg.trim();
    keyArg.toLowerCase();
    if (keyArg.length() == 0) {
      logSerial.printf("KEY_ERR:usage CMD:KEYHOLD <b|c|l|r|u|d|p> <ms>\n");
    } else {
      int idx = -1;
      for (int i = 0; i < KEY_COUNT; ++i) {
        if (keyArg == KEY_SHORT[i]) {
          idx = i;
          break;
        }
      }
      if (idx < 0)
        for (int i = 0; i < KEY_COUNT; ++i) {
          if (keyArg == KEY_NAMES[i]) {
            idx = i;
            break;
          }
        }
      if (idx < 0) {
        logSerial.printf("KEY_ERR:unknown key '%s'\n", keyArg.c_str());
      } else {
        const unsigned long ms = msArg.toInt();
        if (ms == 0) {
          logSerial.printf("KEY_ERR:bad ms '%s'\n", msArg.c_str());
        } else if (!gpio.injectButtonHold(static_cast<uint8_t>(idx), static_cast<uint16_t>(ms))) {
          logSerial.printf("KEY_ERR:busy, previous key still playing\n");
        } else {
          g_lastActivityMs.store(millis());  // 续期屏幕空闲计时(屏休眠时也能唤醒重绘)
          logSerial.printf("KEY_OK:%s\n", KEY_SHORT[idx]);
        }
      }
    }
  } else if (cmd == "CONFIRMHOLD" || cmd.startsWith("CONFIRMHOLD ")) {  // CMD:CONFIRMHOLD [ms] —— 触发"长按确认键"逻辑(默认 600ms)
    // 【作用】串口一键触发"长按 Confirm"语义: 注入一次 Confirm 按下并保持 ms 毫秒(默认 600)后松开,
    //         按住时长计入 getHeldTime(), 上层据此识别为长按 —— 阅读器里 = 加书签 / 查词
    //         (见 EpubReaderActivity.cpp:654/665/674、TxtReaderActivity.cpp:271, 阈值 BOOKMARK_HOLD_MS=400)。
    //         等价于 CMD:KEYHOLD confirm <ms>, 仅作无参便捷别名(省得每次敲按键名与 ms)。
    // 【入参】可选: "CONFIRMHOLD " 之后的毫秒数(如 "CMD:CONFIRMHOLD 600"); 省略则用默认 600ms(> BOOKMARK_HOLD_MS=400)。
    // 【返回值】无。结果经串口回显 KEY_OK:c / KEY_ERR:...。
    //         底层 HalGPIO::injectButtonHold(buttonIndex, holdMs) 见 HalGPIO.h:120, 与 KEYHOLD 共用同一状态机。
    static constexpr uint16_t DEFAULT_CONFIRM_HOLD_MS = 600;  // > ReaderUtils::BOOKMARK_HOLD_MS(400), 稳妥触发书签/查词长按
    String msArg = (cmd.length() > 12) ? cmd.substring(12) : String();  // "CMD:CONFIRMHOLD " 前缀共 12 字符(CONFIRMHOLD+空格)
    msArg.trim();
    uint16_t ms = DEFAULT_CONFIRM_HOLD_MS;
    if (msArg.length() > 0) {
      const unsigned long parsed = msArg.toInt();
      if (parsed == 0 || parsed > 60000) {
        logSerial.printf("KEY_ERR:bad ms '%s'\n", msArg.c_str());
        ms = 0;  // 标记无效, 跳过注入
      } else {
        ms = static_cast<uint16_t>(parsed);
      }
    }
    if (ms != 0) {
      // BTN_CONFIRM = 1(见本文件 KEY_SHORT 表: 0=back 1=confirm 2=left 3=right 4=up 5=down 6=power)
      if (!gpio.injectButtonHold(1 /* BTN_CONFIRM */, ms)) {
        logSerial.printf("KEY_ERR:busy, previous key still playing\n");
      } else {
        g_lastActivityMs.store(millis());  // 续期屏幕空闲计时(屏休眠时也能唤醒重绘)
        logSerial.printf("KEY_OK:c\n");
      }
    }
  } else if (cmd == "REST" || cmd == "rest") {  // CMD:REST —— 静默重启(回主页, 不显示开机动画)
    // 【作用】触发"静默重启": 调用 silentRestart() 在 ESP.restart() 前写入 RTC_NOINIT 标志
    //         (silentRebootMagic + silentRebootTarget=HOME), 使 setup() 解析为 BootResume::Silent,
    //         重启后跳过开机动画(BootActivity / Splash)直达主页, 把 DRAM 堆碎片整理回开机状态。
    //         区别于 CMD:RESTART(普通软重启会重播开机动画)。
    // 【入参】无(命令词本身触发)。
    // 【返回值】无; 调用 silentRestart() 内部 ESP.restart() 后不返回。
    // 【调用链】logSerial 回显 REST_OK → silentRestart() 置 RTC_NOINIT 标志 → ESP.restart() 软复位。
    LOG_INF(TAG, "CMD:REST -> silent restart (target=home, skip boot splash)");
    logSetTxTimeoutMs(10000);  // 临时放宽 TX 超时, 确保回显发出(同 RESTART 处理, 全局 1ms 会丢字节)
    logSerial.println("REST_OK");     // 回显确认(PC 端脚本据此判断指令已收到)
    logSerial.flush();
    logSetTxTimeoutMs(1);  // 恢复 1ms 超时(关键, 别改)
    silentRestart();              // 作用: 置 RTC_NOINIT 静默重启标志(target=HOME) + ESP.restart() 软复位, 不返回
  } else if (cmd == "PULL" || cmd.startsWith("PULL ")) {  // CMD:PULL [root] —— 默认 /cloud, 可指定 /sdcard 等
    // 作用: 把 sdcard 上 root 目录(默认 /cloud)递归打包成二进制流经串口发出, PC 端脚本保存到桌面。
    //       root 解析: "PULL" → /cloud; "PULL /sdcard" → /sdcard。详见 runPullCloud() 注释(协议/防护/API)。
    //       [2026-11-23 CMD 精简] 本指令因 scripts/pull_cloud.py 依赖而保留(其余文件类 CMD 已删)。
    String pullRoot = (cmd == "PULL") ? String("/cloud") : cmd.substring(5);
    pullRoot.trim();
    if (pullRoot.isEmpty()) pullRoot = "/cloud";
    runPullCloud(pullRoot);
  } else if (cmd == "READORI" || cmd == "readori") {  // CMD:READORI —— 翻转阅读方向(Portrait <-> Portrait 180)
    // 【作用】串口下发 "CMD:READORI" 时, 把设置里的阅读方向(Read Ori)在 Portrait 与 Portrait 180(PortraitInverted)之间翻转:
    //         当前是 Portrait 则置为 Portrait 180; 其余(含 Portrait 180 / 横屏)一律置为 Portrait。
    //         翻转后三步: ① SETTINGS.saveToFile() 持久化到 NVS(断电不丢, 设置界面也显示新方向);
    //                    ② ReaderUtils::applyOrientation() 立即把 renderer 切到新方向;
    //                    ③ activityManager.requestUpdateAndWait() 强制当前活动按新方向重绘并刷屏 —— 界面当场生效变化。
    // 【为什么只翻 PORTRAIT/INVERTED】设置项 "Read Ori"(SettingsList.h:298) 在 UI 里就是两选项:
    //         Portrait(PORTRAIT=0) / Portrait 180(INVERTED=2), 对应 GfxRenderer::Orientation::Portrait / PortraitInverted。
    //         横屏(1/3)走长按 ORIENTATION_CHANGE 循环, 不在此指令范围。
    // 【入参】无。【返回值】无; 完成后经 logSerial 打印 READORI_OK:<新方向枚举值> 供 PC 端确认。
    const uint8_t prevOri = SETTINGS.orientation;  // 翻转前方向(0/1/2/3)
    // 翻转: Portrait(0) -> Portrait 180(2); 其余(含 2 与横屏) -> Portrait(0)
    if (prevOri == CrossPointSettings::ORIENTATION::PORTRAIT) {
      SETTINGS.orientation = static_cast<uint8_t>(CrossPointSettings::ORIENTATION::INVERTED);
    } else {
      SETTINGS.orientation = static_cast<uint8_t>(CrossPointSettings::ORIENTATION::PORTRAIT);
    }
    SETTINGS.saveToFile();                                          // ① 持久化到 NVS(kPersistToNvs=true), 下次冷启动仍生效
    ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);  // ② 立即把 renderer 切到新方向(实时, 不依赖重启)
    activityManager.requestUpdateAndWait();                        // ③ 强制当前活动按新方向重绘并刷屏, 界面当场生效变化
    LOG_INF("MAIN", "CMD:READORI orientation %u -> %u (saved + applied)", prevOri, SETTINGS.orientation);
    logSerial.printf("READORI_OK:%u\n", SETTINGS.orientation);
  }
}

// =====================================================================
// runPullCloud —— CMD:PULL [root] 把 sdcard 上 root 目录(默认 /cloud)递归打包成二进制流经串口发出。
//   配套 PC 脚本: scripts/pull_cloud.py(解析该流并把文件存到桌面, 默认 ~/Desktop/crosspoint_cloud)。
// 【协议】(均为 ASCII 控制行 + 紧跟的原始文件字节; 文件字节数由控制行给定, 二进制无需转义):
//   PULL_BEGIN <file_count> <total_bytes>
//   FILE <relpath> <size_bytes>        // 紧跟其后的 <size_bytes> 个原始字节即该文件内容, 不含额外换行
//   ... (每个文件一条 FILE 行 + 原始字节)
//   PULL_END <ok_count> <err_count>
// 【入参】root —— 要打包的根目录(默认 "/cloud"); 可带或不带末尾 '/'(内部会归一化)。
// 【返回值】void。控制行 + 文件字节全部经 logSerial(=Serial, 115200)发出。
// 【防护】递归深度上限 32; 单目录条目上限 2000; 整体文件数上限 ~128k; 无 PSRAM 板用 512B 栈缓冲分块读写,
// 绝不整文件入堆。 【文件 API】Storage.open / openNextFile / getName / isDirectory / fileSize64 / openFileForRead;
// HalFile::read(buf,count)。 【TX 超时】全局 logSetTxTimeoutMs(1) 会让单次 write 只等 1ms 而丢字节,
// 故传输期间临时放宽到 10000ms, 发完立刻恢复(同 SCREENSHOT)。
// =====================================================================
namespace {

// 一条待传输文件: 完整路径 + 相对 root 的路径 + 字节数。
struct PullFileEntry {
  String full;    // 设备上的完整路径, 如 "/cloud/12/foo.txt"
  String rel;     // 相对 root 的路径(用于 PC 端重建目录结构), 如 "12/foo.txt"
  uint64_t size;  // 文件字节数
};

// 作用: 从 dir 起递归收集其下所有普通文件(目录跳过), 写入 out。
// 入参: dir —— 当前目录完整路径(调用方保证末尾带 '/'); root —— 归一化后的根(末尾带 '/'), 用于算 rel; out —— 输出容器;
// depth —— 递归深度(根=0)。 返回值: void。仅读取, 不写 SD。带深度/条目上限保护。
void collectFilesRecursive(const String& dir, const String& root, std::vector<PullFileEntry>& out, int depth) {
  constexpr int kMaxDepth = 32;  // 递归深度上限, 防撑爆任务栈
  if (depth > kMaxDepth) return;
  HalFile d = Storage.open(dir.c_str(), O_RDONLY);
  if (!d || !d.isDirectory()) {
    d.close();
    return;
  }
  constexpr int kMaxEntries = 2000;  // 单目录条目上限, 防刷爆
  char name[128];
  for (HalFile f = d.openNextFile(); f; f = d.openNextFile()) {
    f.getName(name, sizeof(name));  // 取条目名(不含路径)
    String child = dir + name;      // dir 末尾已带 '/', 直接拼
    if (f.isDirectory()) {
      collectFilesRecursive(child, root, out, depth + 1);  // 目录: 递归
    } else {
      out.push_back({child, child.substring(root.length()), f.fileSize64()});  // 文件: 记 full/rel/size
    }
    f.close();
    if (static_cast<int>(out.size()) >= kMaxEntries * 64) break;  // 整体上限防爆(约 128k 文件)
  }
  d.close();
}

}  // namespace

void runPullCloud(const String& rootArg) {
  if (!Storage.ready()) {
    logSerial.printf("PULL_ERR SD not ready (Storage.ready()==false)\n");
    return;
  }
  String root = rootArg;
  if (!root.endsWith("/")) root += "/";  // 归一化: 末尾补 '/', 方便算相对路径
  if (!Storage.exists(root.c_str()) && !Storage.exists(rootArg.c_str())) {
    logSerial.printf("PULL_ERR root not found: %s\n", rootArg.c_str());
    return;
  }

  // ① 递归收集全部普通文件
  std::vector<PullFileEntry> files;
  collectFilesRecursive(root, root, files, 0);

  uint64_t totalBytes = 0;
  for (const auto& e : files) totalBytes += e.size;

  // ② 临时放宽 TX 超时(否则 1ms 超时会丢字节), 发完恢复(同 SCREENSHOT)
  logSetTxTimeoutMs(10000);
  logSerial.printf("PULL_BEGIN %u %llu\n", (unsigned)files.size(), (unsigned long long)totalBytes);

  uint32_t okCount = 0, errCount = 0;
  uint8_t buf[512];  // 512B 栈缓冲, 无 PSRAM 也安全
  for (const auto& e : files) {
    logSerial.printf("FILE %s %llu\n", e.rel.c_str(), (unsigned long long)e.size);
    HalFile fh;
    if (!Storage.openFileForRead("PULL", e.full.c_str(), fh)) {
      logSerial.printf("FILE_ERR %s\n", e.rel.c_str());
      ++errCount;
      continue;
    }
    uint64_t left = e.size;
    bool readOk = true;
    while (left > 0) {
      size_t want = (left < sizeof(buf)) ? (size_t)left : sizeof(buf);
      int got = fh.read(buf, want);  // 分块读(SD) → 分块写(串口), 不整文件入堆
      if (got <= 0) {
        readOk = false;
        break;
      }
      logSerial.write(buf, (size_t)got);
      left -= (uint64_t)got;
      yield();  // 让出 CPU: USB 发送 + 喂看门狗
    }
    fh.close();
    if (readOk && left == 0)
      ++okCount;
    else {
      logSerial.printf("FILE_ERR %s\n", e.rel.c_str());
      ++errCount;
    }
  }

  logSerial.printf("PULL_END %u %u\n", okCount, errCount);
  logSerial.flush();
  logSetTxTimeoutMs(1);  // 恢复 1ms 超时(关键, 别改)
}
