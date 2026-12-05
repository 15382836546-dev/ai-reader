#include "BleTeardown.h"

#include <Arduino.h>  // ESP.getFreeHeap()

#include "Logging.h"       // LOG_INF
#include "NimBLEDevice.h"  // NimBLEDevice::isInitialized() / deinit(true)

#include "activities/sdfileble/SdFileBleActivity.h"
#include "activities/vrcode/VRCodeActivity.h"

// 命名空间作用域的 const 指针具内部链接(C++ 中 const 对象默认 internal linkage),
// 与其它 .cpp 里同名的 TAG(如 VRCodeActivity.cpp 的 "VRCodeActivity")不会 ODR 冲突。
const char* const TAG = "BleTeardown";

void teardownBleForWifi(const char* tag) {
  const int before = ESP.getFreeHeap();

  // 让两页各自认领: 只有真正持有活跃 GATT server 的那一页才会拆栈(其内部先停广播、再断开自己的
  // 所有已连手机), 未持有者仅归零自身句柄。这样无论当前栈归谁, 都不会出现
  // "deinit 时 client 仍活跃" -> ~NimBLEClient::deleteServices() 取指违例的崩溃。
  const bool vrOwned = VRCodeActivity::teardownBleForWifi();
  const bool sdOwned = SdFileBleActivity::teardownBleForWifi();

  // 兜底: 两页都不认领、但栈仍在(异常残留 / 第三方建栈) -> 直接拆。此时无人持有 client, 安全。
  if (!vrOwned && !sdOwned && NimBLEDevice::isInitialized()) {
    LOG_INF(TAG, "[%s] unowned BLE stack found, deinit directly", tag ? tag : "?");
    NimBLEDevice::deinit(true);
  }

  LOG_INF(TAG, "[%s] teardown done (vr=%d sd=%d), free heap %d -> %d bytes",
          tag ? tag : "?", (int)vrOwned, (int)sdOwned, before, ESP.getFreeHeap());
}
