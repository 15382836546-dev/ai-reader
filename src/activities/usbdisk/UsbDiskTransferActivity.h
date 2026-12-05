#pragma once

// UsbDiskTransferActivity — "U-disk transfer" (独占式 U 盘模式) 入口 Activity。
//
// 【独占式设计】
//   SD 卡是固件唯一的存储。把卡以 USB-MSC 暴露给主机时，主机独占该卡做扇区读写，
//   固件必须停止一切对 FAT 卷的访问，否则并发写入会破坏文件系统。因此本界面在进入时：
//     1) requireSdCard() 确保卡已挂载（按需补挂）；
//     2) SdMan.suspendForUsb() 仅卸载 FAT 卷（底层块设备保持 alive，供裸扇区 I/O）；
//     3) freeink::UsbMassStorage::begin(SdMan.blockDevice()) 把卡作为可移动磁盘枚举出来。
//   退出时（按返回键，或主机安全弹出/拔线后 hostConnected() 变 false）反向收尾：
//   end() + SdMan.resumeFromUsb() 重新挂载 FAT 卷 + reloadSdBackedStores() 补读 SD 后端 store。
//
// 【编译守卫】
//   真正的 USB-MSC 逻辑由 FREEINK_CAP_USB_MSC 控制（见 UsbMassStorage.h）。未定义该宏的板型
//   （如 ESP32-C3 无原生 USB OTG）不编译 USB 代码：本 Activity 退化为"本设备不支持"提示，
//   不引用 UsbMassStorage 的任何成员，保证其它 env 仍可编译通过。

#include <string>

#include "activities/Activity.h"

#if FREEINK_CAP_USB_MSC
#include "UsbMassStorage.h"  // freeink::UsbMassStorage：begin(FsBlockDeviceInterface*)/end()/hostConnected()
#endif

class UsbDiskTransferActivity final : public Activity {
 public:
  explicit UsbDiskTransferActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("UsbDiskTransfer", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;

  // 该 Activity 处于栈顶时阻止系统自动休眠：USB 传输期间若进入深睡会断开主机连接。
  bool preventAutoSleep() override { return usbActive_; }

 private:
  // 收尾：停止 USB-MSC 并重新挂载 FAT 卷。幂等——重复调用安全（由 usbActive_ 守卫）。
  void endUsbSession();

  // 在墨水屏上画出当前状态（连接前提示 / 已连接 / 设备不支持）。
  //   state: 0=等待连接提示, 1=已连接, 2=本设备不支持
  void drawState(int state);

#if FREEINK_CAP_USB_MSC
  freeink::UsbMassStorage usbMs_;  // USB-MSC 控制器实例（内部以静态 gMsc 落地 TinyUSB 设备栈）
#endif

  bool usbActive_ = false;        // USB-MSC 是否已成功 begin()；同时作为收尾幂等守卫
  bool wasConnected_ = false;     // 上一轮轮询时主机是否已挂载（用于检测"由连接→断开"的跳变）
  unsigned long connectedLostSince_ = 0;  // 断开观察窗起点(ms)；0=未在观察。用于防抖：tud_mounted()
                                         //   抖降时不立即退出/重绘，持续断开超 kDisconnectDebounceMs 才确认

  // 断开确认防抖时长：tud_mounted() 在主机大量 SCSI 读写时可能瞬时抖降(USB 任务忙于 SD-DMA)，
  // 防抖避免误触发自动退出 + 误触发 baseless 全刷噪点。真实拔出/安全弹出会持续断开，必超此窗。
  static constexpr unsigned kDisconnectDebounceMs = 1500;
};
