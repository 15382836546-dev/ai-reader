#include "DeviceUtils.h"

#include <esp_efuse.h>
#include <esp_mac.h>

#include <cstdint>
#include <cstdio>

#include "Logging.h"
namespace DeviceUtils {
const std::string& getSerialNumber() {
  static std::string ser;
#ifdef SERTEST
  ser = "80:45:6B:49:A6:A8";
  LOG_DBG("DeviceUtils", "getSerialNumber TESTMODE,%s", ser.c_str());
  return ser;
#endif
      if (ser.length() > 0) {
    return ser;
  }
  uint8_t mac[6];
  if (esp_efuse_mac_get_default(mac) == ESP_OK) {
    char buf[18];
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    LOG_DBG("DeviceUtils", "getSerialNumber buf,%s", buf);
    ser = buf;
    return ser;
  }
  return "";
}
}  // namespace DeviceUtils
