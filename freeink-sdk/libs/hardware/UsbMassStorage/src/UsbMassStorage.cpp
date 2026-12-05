#include "UsbMassStorage.h"

#if FREEINK_CAP_USB_MSC

#include <Arduino.h>
#include <USB.h>
#include <USBMSC.h>

// TinyUSB device state/control. Declared here to avoid pulling the full tusb
// header set into this TU; these are plain C symbols from the arduino-esp32 USB
// stack (libarduino_tinyusb.a).
extern "C" bool tud_mounted(void);
// tud_disconnect() detaches the bus (drops the D+ pull-up) so the host sees a
// disconnect; tud_connect() re-asserts the pull-up so the host re-enumerates.
// Used below to force the host to re-query the MSC with media present.
extern "C" bool tud_disconnect(void);
extern "C" bool tud_connect(void);

namespace freeink {
namespace {

USBMSC gMsc;
FsBlockDeviceInterface* gDev = nullptr;
constexpr uint16_t kBlockSize = 512;

// USBMSC read/write callbacks. TinyUSB passes a byte `offset` within the LBA for
// scatter transfers; in practice it is 0 and `bufsize` is a whole number of
// sectors. Route to the block device's sector I/O (SdmmcBlockDevice already
// bounces through DMA-capable memory).
int32_t mscRead(uint32_t lba, uint32_t offset, void* buffer, uint32_t bufsize) {
  if (gDev == nullptr || (bufsize % kBlockSize) != 0) return -1;
  const uint32_t ns = bufsize / kBlockSize;
  if (!gDev->readSectors(lba + offset / kBlockSize, static_cast<uint8_t*>(buffer), ns)) return -1;
  return static_cast<int32_t>(bufsize);
}

int32_t mscWrite(uint32_t lba, uint32_t offset, uint8_t* buffer, uint32_t bufsize) {
  if (gDev == nullptr || (bufsize % kBlockSize) != 0) return -1;
  const uint32_t ns = bufsize / kBlockSize;
  if (!gDev->writeSectors(lba + offset / kBlockSize, buffer, ns)) return -1;
  return static_cast<int32_t>(bufsize);
}

// Accept host START/STOP UNIT (spin-up/eject) — nothing to gate; the medium is
// always present while active.
bool mscStartStop(uint8_t /*power_condition*/, bool /*start*/, bool /*load_eject*/) { return true; }

}  // namespace

bool UsbMassStorage::begin(FsBlockDeviceInterface* dev) {
  if (_active || dev == nullptr) return false;
  const uint32_t sectors = dev->sectorCount();
  if (sectors == 0) return false;  // no card / not mounted

  gDev = dev;
  gMsc.vendorID("FreeInk");
  gMsc.productID("SD Card");
  gMsc.productRevision("1.0");
  gMsc.mediaPresent(true);
  gMsc.isWritable(true);
  gMsc.onStartStop(mscStartStop);
  gMsc.onRead(mscRead);
  gMsc.onWrite(mscWrite);
  if (!gMsc.begin(sectors, kBlockSize)) {
    gDev = nullptr;
    return false;
  }
  USB.begin();
  // Force host re-enumeration. arduino-esp32's USB.begin() is idempotent
  // (if(!_started) guard in cores/esp32/USB.cpp), so when this runs after the
  // boot-time USB.begin() (triggered by ARDUINO_USB_ON_BOOT && !ARDUINO_USB_MODE),
  // the call above is a no-op and the host still sees the MSC with no medium
  // (media_present was false at boot). Toggle the bus: detach (D+ low) so the
  // host drops the device, wait for the disconnect to register, then re-attach
  // so it re-enumerates and now queries the MSC with media_present() == true.
  // [2026-11-02 实机取证] CFG_TUD_MSC_REMOVABLE 未定义(预编译库 RMB=0) → LUN 是"固定盘",
  //   macOS 不会像读卡器那样轮询介质插入, 重枚举是唯一入口。首次实机 log 显示: 断开/重连均发生
  //   (CDC 串口掉线重连), 但主机 25s 内从未 SET_CONFIGURATION(tud_mounted() 恒 false)——疑似
  //   macOS 对"刚 surprise-removal 的端口"有去抖, 200ms 内重新上拉太快。放宽到 500ms。
  //   设备侧 tud_connected/tud_mounted 状态轮询日志在 UsbDiskTransferActivity::loop(), 下轮实测定位。
  tud_disconnect();
  delay(500);
  tud_connect();
  _active = true;
  return true;
}

void UsbMassStorage::end() {
  if (!_active) return;
  gMsc.end();
  gDev = nullptr;
  _active = false;
}

bool UsbMassStorage::hostConnected() const { return _active && tud_mounted(); }

}  // namespace freeink

#endif  // FREEINK_CAP_USB_MSC
