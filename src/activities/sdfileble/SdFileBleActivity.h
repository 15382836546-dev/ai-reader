#pragma once

#include "activities/Activity.h"
// SD 蓝牙文件传输页: 进入后起一个 NimBLE GATT server(peripheral 角色),
// 手机 App 连接后下发指令打开 SD 卡上的某个文件夹, 设备枚举该目录内容
// (文件名 / 是否目录 / 大小) 拼成 JSON, 经 BLE notify 切片推回手机。
// 协议(手机 -> 设备, WRITE 本特征):
//   {"cmd":"sd","op":"hello"}                       -> 设备回 {"cmd":"sd","op":"hello","result":"ok"}
//   {"cmd":"sd","op":"open","path":"/books"}        -> 设备枚举目录并回 {"cmd":"sd","op":"list",...}
//   {"cmd":"sd","op":"open"}  (无 path)             -> 默认打开根目录 "/"
//   {"cmd":"sdexit"}                                -> 设备结束本页(回首页)
// 协议(设备 -> 手机, NOTIFY, 超长按 200 字节切片, 手机需在本轮请求内拼接):
//   {"cmd":"sd","op":"list","path":"/books","entries":[{"n":"a.epub","d":0,"s":1234},{"n":"sub/","d":1,"s":0}]}
//   {"cmd":"sd","op":"error","msg":"path not found"}
//   d=1 表示目录(s 恒为 0), d=0 表示文件(s 为字节大小)。
// 注: BLE 栈的完整拆除沿用 VRCodeActivity 的 stopBluetoothFull() 顺序(先停广播 -> 断手机 -> deinit(true)),
//     退出本页即归还 BT 控制器内存; 两个 Activity 切换时 BLE 已被对方完整拆除, 本页静态全局从零建栈, 不会重复服务。
class SdFileBleActivity final : public Activity {
  void onEnter() override;
  void onExit() override;
  // 作用: 每帧轮询输入 + 消费"手机请求打开目录"的标志, 在主任务上下文安全枚举 SD(不碰 FATFS 于 NimBLE 回调任务内)。
  void loop() override;
  void render(RenderLock&&) override;
  // 作用: 启动 BLE GATT server(peripheral 角色), 广播配对服务, 让手机 App 连接后下发打开目录指令。
  void startBluetooth();
  // 作用: 完整拆除 BLE 栈(停广播 -> 断手机 -> deinit(true) 释放内存), 退出页时调用。
  void stopBluetoothFull();

 public:
  // 作用: 对外暴露的 BLE 完整拆除入口 —— 供非 Activity 代码(如启动 WebServer 前)回收 BT 控制器内存(约 45KB)。
  // 【为什么必须由本文件实现】srv/svc/chr/cb 是本 .cpp 的文件内静态指针(.cpp:60-63); 拆除与归零必须在
  //   同一编译单元内完成, 否则外部 deinit 后指针悬空 -> 下次进本页 startBleStack() 的 `srv == nullptr`
  //   守卫失效 -> 复用已释放对象 -> 崩溃。
  // 【返回值】true = 本页持有活跃 GATT server, 已按安全顺序拆除并归零;
  //          false = 本页无活跃 server(未认领该栈), 仅归零自身句柄, 不动别人的栈。
  static bool teardownBleForWifi();
  explicit SdFileBleActivity(GfxRenderer& renderer, MappedInputManager& input)
      : Activity("SdFileBle", renderer, input) {}
};
