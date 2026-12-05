#pragma once

#include <string>  // [2026-10-20] lastRenderedSig_ 成员用 std::string 存界面内容签名(内容未变则不刷屏)
#include "activities/Activity.h"
#include <I18n.h>  // [2026-10-31] StrId(titleId_ 页标题参数) 来源
#include "SilentRestart.h"  // [导航记录 2026-09-22] kNav* 路径常量 + recordNavigation(): VRCode 解耦"返回目标"靠调用方传入
// 设备配对页: 把本机序列号(实为出厂 MAC)渲染成二维码, 供 CrossPoint 手机 App 扫码绑定,
// 绑定后即可从 App 直接向本设备推送书籍。页面自身是只读展示, 唯一交互是"返回"。
// BLE 实现改用 NimBLE-Arduino(NimBLEDevice / NimBLEServer), 不再依赖 Bluedroid 的
// esp_bt_main.h / esp_gap_ble_api.h / esp_gatts_api.h —— 那三个头是 Bluedroid 原生 API,
// 而 S3 预编译包后端是 NimBLE, 既无对应头也无对应 .a, include 必然失败(头都找不到)。
class VRCodeActivity final : public Activity {
  void onEnter() override;
  void onExit() override;
  // 作用: 每帧轮询输入, 处理唯一的交互——退出本页。不重写它的话 Back 键无人接管, 页面会卡死出不去。
  void loop() override;
  void render(RenderLock&&) override;
  // 作用: 启动 BLE GATT server(peripheral 角色), 广播配对服务, 让手机 App 扫码后连接并推送书籍。
  //       进入时完整 init, 离开时由 stopBluetooth() 整体 deinit, init/deinit 对称, 不会双初始化。
  void startBluetooth();
  // 作用: 停止 BLE 广播并释放本项目 new 的回调对象 cb, 但【不整套 deinit】。
  //       原因: deinit(true) 会在 BLE host 任务拆栈时删除内部 client → deleteServices() 在竞争态跳空(取指违例),
  //       该崩溃只在退出 VR 页触发。故保留 NimBLE 栈与 server/service 存活, 下次进入由 startBluetooth 复用。
  void stopBluetooth();

  // [e39p1 低内存救急 2026-09-08] 差分基准帧缓冲 _prevFb(51.75KB) 回收状态: VR UI 活跃期间持续释放,
  //   给 BLE 建栈 / esp_wifi_init 腾连续 DRAM(缓解日志里 BLE_INIT: Malloc failed)。参考 CloudBookDownloadActivity。
  //   机制: loop() 里 ping-pong —— 首帧渲染完成(+延时)后释放; 若渲染把 _prevFb 经 ensurePrevFrameBuffer
  //   重建回来, 重挂计时再释放, 尽量让 _prevFb 在内存压力窗口保持释放态。onExit 统一恢复。
  bool prevFbReleased_ = false;     // _prevFb 是否已释放(释放后置 true, onExit 据此恢复)
  bool prevFbReallocated_ = false;  // _prevFb 曾被渲染重建(内容=全白), onExit 需走 ensure+全清恢复路径
  uint32_t prevFbRelMs_ = 0;        // _prevFb 释放计时基准(millis()), 独立于 s_enterMs(误退闸门), 避免互相干扰
  // [2026-10-20 不闪优化] 界面内容签名: render() 计算本帧"会画到屏上的全部动态内容"的签名, 与上帧相同且已画过至少一次
  //   => 整帧跳过(不 clearScreen / 不 displayBuffer), 杜绝"内容未变却反复 displayBuffer"导致的重复 GC 黑闪。
  //   本页 _prevFb 常处释放态(见上三组 ping-pong 成员), 每次 displayBuffer 都降级为 baseless FULL refresh = 黑闪,
  //   故该优化直接对应"界面没有变化时不刷新屏幕"的需求。
  std::string lastRenderedSig_;      // 上一次已绘制帧的内容签名(空串=尚未绘制过)
  bool everRendered_ = false;        // 是否已至少成功绘制过一帧(保证首次进入必画, 不清空则重进可能误跳过)
  bool deferPostFirstRender_ = false;// [2026-10-20 不闪优化] 首帧画完后再释放 _prevFb + 起 Wi-Fi 扫描(首帧用保留基准差分, 不黑闪)
  // [导航记录 2026-09-22] 由构造参数传入的"返回目标": 跳转本页时调用方记录其自身页面与列表索引,
  //   供 onExit 触发静默重启时据此恢复到上一个页面(而非硬耦合 kNavSettings)。onEnter 记 kNavVrCode
  //   (页内 NimBLE 建栈失败重启重进本页), onExit 记 returnNavPath_/returnListIndex_(退出驱动重启回上一页)。
  //   本类不关心"上一个页面叫什么", 只负责回放调用方给的值 —— 与具体父页解耦。
  const char* returnNavPath_ = kNavHome;  // 默认回主页(CMD:VR / 路由恢复等无明确父页场景)
  int32_t returnListIndex_ = 0;           // 默认定位首项(listIndex 默认 0)
  // [2026-10-31] 二维码页标题栏文案(绑定设备 / 重新配网 切换)与二维码 ":wifiReset" 后缀开关, 均由构造参数注入。
  StrId titleId_ = StrId::STR_PHONE_PAIRING;  // 默认 "Phone Pairing"(绑定设备); 重新配网入口覆盖为 STR_QR_RECONFIG_TITLE
  bool appendWifiReset_ = false;              // 二维码载荷末尾是否追加 ":wifiReset"(默认关: CMD:VR / 路由恢复等保持原行为)
  // [2026-10-31 重新配网页文案] 步骤区文案与 Notes 区显隐, 均由构造参数注入。
  StrId stepId_ = StrId::STR_QR_STEP_SCAN;  // 步骤区文案(默认原"扫描下方二维码"; 重新配网入口传 STR_QR_RECONFIG_STEP)
  bool showNotes_ = true;                   // 是否绘制"注意事项"区(默认画; 重新配网入口传 false 整块删除)
 public:
  // 作用: 对外暴露的 BLE 完整拆除入口 —— 供非 Activity 代码(如启动 WebServer 前)回收 BT 控制器内存(约 45KB)。
  // 【为什么必须由本文件实现】srv/svc/chr/cb 是本 .cpp 的文件内静态指针(.cpp:61-64)。若外部直接调
  //   NimBLEDevice::deinit(true) 而不归零, 这些指针会变悬空; 下次进本页时 startBleStack() 的
  //   `srv == nullptr` 守卫失效 -> 复用已释放对象 -> 崩溃。故"拆栈 + 归零"必须在同一编译单元内完成。
  // 【返回值】true = 本页持有活跃 GATT server, 已按安全顺序(停广播->断 peer->deinit)拆除并归零;
  //          false = 本页无活跃 server(未认领该栈), 仅归零自身句柄, 不动别人的栈。
  static bool teardownBleForWifi();
  // [导航记录 2026-09-22] returnNavPath / returnListIndex: 由【调用方】在跳转时传入"上一个页面 + 其列表选中项",
  //   供 onExit 触发静默重启时恢复到该页面并定位到 listIndex。本类不写死父页, 彻底解耦。
  //   listIndex 默认 0; 无明确父页(CMD:VR / 路由恢复)时父页默认 kNavHome。
  // [2026-10-31] titleId: 二维码页标题栏文案(默认 STR_PHONE_PAIRING=绑定设备; 重新配网入口传 STR_QR_RECONFIG_TITLE)。
  //   appendWifiReset: 二维码载荷末尾是否追加 ":wifiReset" 后缀(手机 App 据此后缀识别"需重置网络后重配")。
  // [2026-10-31 重新配网页文案] stepId: 步骤区文案(默认 STR_QR_STEP_SCAN; 重新配网入口传 STR_QR_RECONFIG_STEP);
  //   showNotes: 是否绘制"注意事项"区(默认 true; 重新配网入口传 false, 该页只留步骤一句 + 二维码)。
  explicit VRCodeActivity(GfxRenderer& renderer, MappedInputManager& input,
                          const char* returnNavPath = kNavHome, int32_t returnListIndex = 0,
                          StrId titleId = StrId::STR_PHONE_PAIRING, bool appendWifiReset = false,
                          StrId stepId = StrId::STR_QR_STEP_SCAN, bool showNotes = true)
      : Activity("VRCodeActivity", renderer, input),
        returnNavPath_(returnNavPath), returnListIndex_(returnListIndex),
        titleId_(titleId), appendWifiReset_(appendWifiReset),
        stepId_(stepId), showNotes_(showNotes) {}
};
