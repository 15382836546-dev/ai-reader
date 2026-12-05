# 教程：从零写一个独立的网络监控器 `NetworkMonitor`（含开机 Wi-Fi 多次重试）

> 适用：ESP32 / ESP32-S3 + Arduino 框架 + FreeRTOS。
> 目标读者：想在嵌入式项目里把"Wi-Fi 连通性判断"做成**独立、可复用、无内存泄漏、线程安全**工具的同学。
> 配套代码即本项目 `src/network/NetworkMonitor.h` / `NetworkMonitor.cpp`，以及下面"开机重试"一节可直接粘贴进 `main.cpp` 的 `connectSavedWifiAtBoot()`。

---

# 第一部分：NetworkMonitor 一步一步写

## 第 0 步：先想清楚"为什么要抽出来"

一个阅读器 / IoT 设备里，**很多模块都要知道"现在有没有网"**：

- WebSocket 管理器（`WebSocketManager`）——有网才建连，断网立刻断开；
- UI——顶栏显示 Wi-Fi 图标、断网弹提示；
- OTA / 同步——没网就别发起 HTTP。

如果让每个模块各自 `while (!WiFi.status()==WL_CONNECTED) delay(...)` 轮询，会出现三个问题：

1. **重复劳动**：N 个模块各自轮询，CPU 白白空转；
2. **感知延迟不一**：A 模块 1s 查一次、B 模块 5s 查一次，状态对不齐；
3. **难维护**：哪天想加"拿到 IP 才算通"的判定，得改 N 处。

**正确做法**：把"探测网络"做成**一个后台任务 + 一个单例工具类**，谁想知道网络状态，要么读 `isUp()`（O(1) 原子读），要么 `addListener()` 注册回调（跳变时通知你）。`NetworkMonitor` 就是这个工具。

设计原则先记牢（后面每一步都围绕它）：

| 原则 | 做法 |
|---|---|
| 单写者 | 所有 `WiFi.*` 调用只在 `NetworkMonitor` 自己的后台任务里做，别的模块只读结果 |
| 跨任务只读 | 连通态用 `std::atomic<bool>`，读它不需要锁 |
| 跳变才通知 | 用 `bool up` 和上次比较，只在"变 UP / 变 DOWN"时触发回调，避免每轮刷屏 |
| 无泄漏 | 单例进程生命周期内不析构；`stop()` / 析构统一回收任务、锁、监听器 |
| 轻量回调 | 回调跑在监控任务上下文，只能置标志/打日志，**不能上屏、不能做 SD IO、不能长阻塞** |

---

## 第 1 步：定接口（先写头文件骨架）

一个工具类该长什么样，先把"对外能干什么"列清楚：

```cpp
class NetworkMonitor {
 public:
  static NetworkMonitor& instance();   // 单例
  bool start();                        // 启动后台探测任务(幂等)
  void stop();                         // 停止任务 + 回收(幂等)
  bool isUp() const;                   // 当前是否"已连上且拿到 IP"(跨任务安全)
  void addListener(OnNetworkChange cb);// 注册监听器(可多个,状态跳变时全部触发)
 private:
  NetworkMonitor();
  ~NetworkMonitor();
  // ... 后台任务 + 探测 + 广播 的内部函数(见后面)
};
```

回调类型单独定义（**放在头文件顶层**，这样别的模块 `include` 后也能直接用）：

```cpp
// 网络变化回调: up=true 表示已连上 WiFi 且拿到非 0 IP(真正可通信)
// 注意: 回调运行在 NetworkMonitor 的后台任务上下文,务必保持轻量。
using OnNetworkChange = std::function<void(bool up)>;
```

> 💡 为什么用 `std::function` 而不是函数指针？因为 `std::function` 能接 lambda / 成员函数绑定，业务层写 `addListener([](bool up){ ... })` 最顺手。代价是一点堆分配，但监听器只在启动时注册几次，无所谓。

---

## 第 2 步：写完整的头文件

把包含的头文件、每个头提供的符号、类的私有成员一次写清。项目里约定**文件头要有"引入头文件及其提供的宏/类型/函数"清单**，照做：

```cpp
#pragma once

// 引入头文件及其提供的【宏 / 类型 / 函数】
//   Arduino.h            → millis()、IPAddress、delay()
//   WiFi.h               → WiFiClass(WiFi)、WL_CONNECTED、WiFi.status()/localIP()
//   freertos/FreeRTOS.h  → BaseType_t/TickType_t、pdPASS/pdTRUE、pdMS_TO_TICKS()、
//                          xTaskCreatePinnedToCore()/vTaskDelete()
//   freertos/task.h      → TaskHandle_t
//   freertos/semphr.h    → xSemaphoreCreateMutex()/xSemaphoreTake/Give()/vSemaphoreDelete()
//   <atomic>             → std::atomic<bool>:跨任务无锁连通态
//   <functional>         → std::function:监听器回调
//   <vector>             → std::vector:存多个监听器
//   "Logging.h"          → LOG_INF/LOG_DBG/LOG_ERR
#include <Arduino.h>
#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <atomic>
#include <functional>
#include <vector>
#include "Logging.h"

using OnNetworkChange = std::function<void(bool up)>;

class NetworkMonitor {
 public:
  static NetworkMonitor& instance();

  bool start();
  void stop();
  bool isUp() const { return up_.load(); }   // atomic 读,跨任务安全

  void addListener(OnNetworkChange cb);

 private:
  NetworkMonitor();
  ~NetworkMonitor();
  NetworkMonitor(const NetworkMonitor&) = delete;
  NetworkMonitor& operator=(const NetworkMonitor&) = delete;

  static void taskTrampoline(void* arg);
  void taskLoop();

  bool probeNow() const;          // 实际读 WiFi.status()+localIP()
  void commitState(bool up);      // 跳变时更新 atomic + 广播监听器

  TaskHandle_t      taskHandle_  = nullptr;
  bool              running_     = false;
  std::atomic<bool> up_{false};
  unsigned long     lastProbeMs_ = 0;
  std::vector<OnNetworkChange> listeners_;
  SemaphoreHandle_t listenersMtx_ = nullptr;   // 保护 listeners_ 并发

  static constexpr unsigned long kProbeMs   = 1000;  // 探测间隔(节流)
  static constexpr unsigned long kTickMs    = 50;    // 主循环节拍
  static constexpr UBaseType_t   kTaskPrio   = 1;
  static constexpr BaseType_t   kTaskCore   = 1;
  static constexpr uint32_t     kTaskStack  = 2048;  // ≈8KB,够用
};
```

几个关键点：
- **构造函数私有 + 删拷贝** → 强制走单例，防止被复制出第二份导致双任务。
- **`up_` 是 `atomic`** → `isUp()` 在任何任务里读都不会有数据竞争。
- **`listenersMtx_`** → 监听器列表会被"注册（可能来自别的任务）"和"触发（监控任务里）"同时碰，必须用互斥锁保护。
- **栈 2048 字**：这个任务只做 `WiFi.status()` 这种轻量调用，栈需求极小；别像 WebSocket 任务那样给 10K（那是给 TLS 握手留的）。

---

## 第 3 步：实现单例

```cpp
NetworkMonitor& NetworkMonitor::instance() {
  static NetworkMonitor inst;   // 函数内静态: 第一次调用时构造,C++11 起线程安全
  return inst;
}

NetworkMonitor::NetworkMonitor() = default;

NetworkMonitor::~NetworkMonitor() {
  stop();   // 兜底: 任何路径析构都能回收资源,不泄漏
}
```

> 💡 单例的生命周期是"整个进程"。ESP32 不会在正常运行时销毁它（只有重启才结束），所以析构里调 `stop()` 主要是防御性写法，保证测试/异常路径也干净。

---

## 第 4 步：后台任务的起与停（`start` / `stop` / 跳板）

FreeRTOS 的任务函数**必须是普通函数或静态函数**，不能直接用成员函数（因为成员函数隐含 `this` 指针）。标准套路是"静态跳板 + 把 `this` 当参数传进去"：

```cpp
bool NetworkMonitor::start() {
  if (running_) return true;                 // 已在运行 → 幂等返回
  if (!listenersMtx_) {
    listenersMtx_ = xSemaphoreCreateMutex(); // 先建锁(监听器注册可能早于 start)
  }
  const BaseType_t rc = xTaskCreatePinnedToCore(
      &taskTrampoline,   // 任务函数(静态跳板)
      "NetMon",          // 任务名(调试可见)
      kTaskStack,        // 栈大小(字)
      this,              // 参数: 把 this 传进去
      kTaskPrio,         // 优先级
      &taskHandle_,      // 句柄(供 stop 删除)
      kTaskCore);        // 绑定的核
  if (rc != pdPASS) {
    LOG_ERR("NET", "start failed: xTaskCreatePinnedToCore rc=%d", (int)rc);
    if (listenersMtx_) { vSemaphoreDelete(listenersMtx_); listenersMtx_ = nullptr; }
    return false;
  }
  running_ = true;
  LOG_INF("NET", "started");
  return true;
}

void NetworkMonitor::stop() {
  if (!running_ && !taskHandle_) return;      // 幂等
  running_ = false;
  if (taskHandle_) {
    vTaskDelete(taskHandle_);                 // 删任务(此刻无并发访问,安全)
    taskHandle_ = nullptr;
  }
  if (listenersMtx_) {
    vSemaphoreDelete(listenersMtx_);          // 删互斥锁,内核对象不泄漏
    listenersMtx_ = nullptr;
  }
  listeners_.clear();                         // std::function 内部资源随之释放
  up_.store(false);
  LOG_INF("NET", "stopped");
}

// 静态跳板: 把 void* 还原成 NetworkMonitor*,转进成员函数
void NetworkMonitor::taskTrampoline(void* arg) {
  static_cast<NetworkMonitor*>(arg)->taskLoop();
  vTaskDelete(nullptr);   // 保险:taskLoop 是死循环,正常走不到这
}
```

**要点**：
- `start()` 创建锁和任务，失败要**回滚已建的资源**（删锁），否则半初始化状态会泄漏。
- `stop()` 用 `running_=false` 通知 `taskLoop` 退出，再 `vTaskDelete`；锁和监听器一并清掉。
- "静态跳板"是 ESP32 + C++ 成员函数做 FreeRTOS 任务的**固定写法**，记住即可。

---

## 第 5 步：探测逻辑（`probeNow` + `taskLoop` 节流）

"探测"就是读一次真实 WiFi 状态。**关键判定**：`WL_CONNECTED` 只代表 L2 连上（认证完成），**未必拿到 IP**；很多网络操作必须等拿到非 `0.0.0.0` 的 IP 才可用。所以：

```cpp
bool NetworkMonitor::probeNow() const {
  // 作用: 读全局 L2 状态; localIP() 非 0.0.0.0 才算真正拿到可通信的 IP
  return (WiFi.status() == WL_CONNECTED) && (WiFi.localIP() != IPAddress(0, 0, 0, 0));
}
```

后台任务主体：**每 50ms 跑一轮，但每 1s 才真正探测一次**（节流），其余时间只是 `vTaskDelay` 让出 CPU：

```cpp
void NetworkMonitor::taskLoop() {
  while (running_) {
    const unsigned long now = millis();
    if (now - lastProbeMs_ >= kProbeMs) {   // 每 kProbeMs(1s) 才探测
      lastProbeMs_ = now;
      commitState(probeNow());
    }
    vTaskDelay(pdMS_TO_TICKS(kTickMs));      // 让出 CPU,喂看门狗,也保证 stop 及时响应
  }
}
```

> 为什么不全速轮询？`WiFi.status()` / `localIP()` 内部有锁和 lwIP 交互，1s 一次足够感知网络变化，又几乎零开销。

---

## 第 6 步：跳变广播（`commitState` + 多监听器 + 互斥锁）

**只在状态真正变化时才更新 + 通知**，避免每轮都刷回调。多个监听器要遍历触发，所以用互斥锁保护列表：

```cpp
void NetworkMonitor::commitState(bool up) {
  if (up == up_.load()) return;             // 没变 → 直接返回(核心: 跳变才处理)
  up_.store(up);
  LOG_INF("NET", "network %s", up ? "UP" : "DOWN");
  if (listenersMtx_) {
    xSemaphoreTake(listenersMtx_, portMAX_DELAY);   // 持锁遍历,防与 addListener 竞争
    for (auto& cb : listeners_) {
      if (cb) cb(up);                        // 广播给所有消费者(务必轻量!)
    }
    xSemaphoreGive(listenersMtx_);
  }
}

void NetworkMonitor::addListener(OnNetworkChange cb) {
  if (!cb) return;                          // 空回调忽略
  if (!listenersMtx_) listenersMtx_ = xSemaphoreCreateMutex();
  xSemaphoreTake(listenersMtx_, portMAX_DELAY);
  listeners_.push_back(std::move(cb));      // 追加(可注册多个)
  xSemaphoreGive(listenersMtx_);
}
```

**并发安全模型**：
- `taskLoop` 是唯一写 `listeners_` 的（触发时读）；
- `addListener` 可能在别的任务里调用（写 `listeners_`）；
- 两者用同一把 `listenersMtx_` 互斥 → 不会出现"遍历到一半被 push_back 撑爆迭代器"的竞争。
- `up_` 是 `atomic`，读它不需要这把锁，所以 `isUp()` 无锁、极快。

---

## 第 7 步：线程安全 & 无泄漏 自检清单

写完对着这张表过一遍：

| 检查项 | 本实现做法 | 漏了会怎样 |
|---|---|---|
| WiFi API 是否只在一个任务里调 | 是（`taskLoop` 单写者） | 跨任务调 `WiFi.*` 可能踩 lwIP 锁 |
| 跨任务读连通态要不要锁 | 不需要（`atomic`） | 读到撕裂值 |
| 监听器列表并发 | 互斥锁保护 | 遍历/添加竞争崩溃 |
| 任务能否重复创建 | `start()` 幂等（`running_` 守卫） | 起一堆重复任务 |
| 资源回收 | `stop()` 删任务+删锁+清列表；析构兜底 | 内核对象 / 内存泄漏 |
| 回调是否轻量 | 文档强制约定 + 只置标志/打日志 | 卡死监控任务、连带丢 WiFi |

---

## 第 8 步：怎么用

```cpp
#include "network/NetworkMonitor.h"

void setup() {
  // 1) 注册监听器(建议在 start 之前;可注册多个)
  NetworkMonitor::instance().addListener([](bool up) {
    LOG_INF("APP", "WiFi %s", up ? "UP" : "DOWN");
    // 注意: 这里别直接上屏/读 SD,想刷新 UI 就置个标志然后 requestUpdate()
  });

  // 2) 启动监控(幂等,重复调无副作用)
  NetworkMonitor::instance().start();

  // 3) 任意地方想查网络,直接读(跨任务安全):
  if (NetworkMonitor::instance().isUp()) {
    // 发起 HTTP / WS ...
  }
}
```

配套的 `WebSocketManager` 就完全不再碰 `WiFi`，它只做：

```cpp
// WebSocketManager::taskLoop() 里
const bool netUp = NetworkMonitor::instance().isUp();
if (netUp != netUp_.load()) {            // 本地跳变检测
  netUp_.store(netUp);
  if (!netUp) teardownWs();              // 断网: 立刻断开 WS
  if (netChangeCb_) netChangeCb_(netUp);
}
```

——网络判断彻底从 WS 里消失，职责清晰。

---

# 第二部分：开机时多次尝试连 Wi-Fi（最多 3 次，失败即放弃）

## 动机

本项目 `main.cpp` 里现成的 `connectSavedWifiAtBoot()` 是这样：

```cpp
static bool connectSavedWifiAtBoot() {
  // ... 取已保存凭据 cred ...
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(cred->ssid.c_str(), cred->password.c_str());  // 非阻塞,立即返回
  return true;   // ← 不管连没连上,直接返回了
}
```

问题在于：`WiFi.begin()` 是**非阻塞**的——它只"发起"连接，真正的关联 + DHCP 拿 IP 由底层 Wi-Fi 任务异步完成（弱信号下可能要几百毫秒到几秒）。原实现发起后立刻返回，**从不等待、也不重试**：

- 强信号时碰巧连上了；
- 弱信号 / 首次 `esp_wifi_start` 拉起 lwIP 慢时，后面立刻发起的网络请求就会 `TCP connect failed`。

我们要改成：**有保存凭据就循环尝试，每次带超时等待，最多 3 次；3 次都失败就彻底放弃（关掉自动重连），不再尝试。**

## 设计选择：阻塞 vs 后台任务

| 方案 | 做法 | 风险 |
|---|---|---|
| A. 在 `setup()` 里直接阻塞等 | `for` 循环里 `delay` 等连接 | **会卡住整个启动主流程**，可能触发**任务看门狗**（设备重启） |
| B. ✅ 起一个独立后台任务做重试 | `connectSavedWifiAtBoot()` 只 `xTaskCreate` 一个任务去重试 | 主流程继续走、UI 不卡、看门狗安全 |

**强烈推荐方案 B**。下面给的就是方案 B 的可粘贴实现。

## 完整实现（可直接替换 `main.cpp` 的 `connectSavedWifiAtBoot`）

先抽一个"挑凭据"的小函数（逻辑和原来一致：优先上次连的，没有就取第一条）：

```cpp
// 作用: 从 WifiCredentialStore 挑一个开机要连的凭据(优先 lastConnected,否则取第一条)
// 返回: 命中返回指针(指向 store 内部对象,生命周期覆盖本次启动);无凭据返回 nullptr
static const WifiCredential* pickBootCredential() {
  const std::string& lastSsid = WIFI_STORE.getLastConnectedSsid();
  const WifiCredential* cred = lastSsid.empty() ? nullptr : WIFI_STORE.findCredential(lastSsid);
  if (!cred) {
    const auto& all = WIFI_STORE.getCredentials();
    if (!all.empty()) cred = &all.front();
  }
  return cred;
}
```

后台重试任务（核心）：

```cpp
// 作用: 后台重试连已保存 WiFi,最多 3 次,单次超时 kAttemptTimeoutMs;
//       全失败则关掉驱动层自动重连,做到"失败 3 次后不再尝试"。
// 运行在独立 FreeRTOS 任务(非主启动流程),故可安全阻塞等待而不卡 UI/看门狗。
static void wifiBootConnectTask(void* arg) {
  (void)arg;
  const WifiCredential* cred = pickBootCredential();
  if (!cred) { vTaskDelete(nullptr); return; }   // 没凭据,直接退

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);   // 连上后驱动层仍自动重连(应对瞬时掉线)

  constexpr int          kMaxAttempts       = 3;     // 最多尝试次数
  constexpr unsigned long kAttemptTimeoutMs = 8000;  // 单次连接等待上限(8s)
  bool connected = false;

  for (int attempt = 1; attempt <= kMaxAttempts && !connected; ++attempt) {
    LOG_INF("MAIN", "WiFi boot connect attempt %d/%d -> %s",
            attempt, kMaxAttempts, cred->ssid.c_str());

    // 发起连接(非阻塞)
    if (cred->password.empty()) WiFi.begin(cred->ssid.c_str());
    else                        WiFi.begin(cred->ssid.c_str(), cred->password.c_str());

    // 在超时内等待"连上且拿到 IP"
    const unsigned long t0 = millis();
    while (millis() - t0 < kAttemptTimeoutMs) {
      if (WiFi.status() == WL_CONNECTED &&
          WiFi.localIP() != IPAddress(0, 0, 0, 0)) {
        connected = true;
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(100));   // 让出 CPU 喂本任务看门狗,不忙等
    }

    if (!connected) {
      WiFi.disconnect(false);          // 清掉本次失败态(false=不关射频,便于重试)
      vTaskDelay(pdMS_TO_TICKS(500));  // 退避 0.5s 再试下一次
    }
  }

  if (connected) {
    LOG_INF("MAIN", "WiFi boot connect OK, IP=%s", WiFi.localIP().toString().c_str());
    // 成功: 可在此置 g_wifiReady=true(其它模块/NetworkMonitor 会自动感知)
  } else {
    // 失败 3 次 → 彻底放弃: 关掉驱动层自动重连,不再有任何"后台尝试"
    WiFi.setAutoReconnect(false);
    LOG_INF("MAIN", "WiFi boot connect FAILED after %d attempts, give up", kMaxAttempts);
  }
  vTaskDelete(nullptr);   // 任务完成,自删(不占资源)
}
```

把原来的 `connectSavedWifiAtBoot()` 改成"有凭据就起后台任务"：

```cpp
// 作用: 开机主动连已保存网络。非阻塞: 只起一个后台重试任务,主启动流程不阻塞。
// 返回: true=已发起(有可用凭据); false=无凭据,跳过。
static bool connectSavedWifiAtBoot() {
  if (!pickBootCredential()) {
    LOG_DBG("MAIN", "Boot auto-connect skipped: no saved WiFi credential");
    return false;
  }
  // 起独立任务做"最多 3 次重试",setup() 不等它,继续往下走
  const BaseType_t rc = xTaskCreatePinnedToCore(
      &wifiBootConnectTask, "WiFiBoot", 4096, nullptr, 1, nullptr, 1);
  if (rc != pdPASS) {
    LOG_ERR("MAIN", "WiFiBoot task create failed rc=%d", (int)rc);
    return false;
  }
  return true;
}
```

> 原调用点 `setup()` 里的 `connectSavedWifiAtBoot();` **不用改**——它已经只管"发起"，现在发起的是后台任务而已。

## 和 NetworkMonitor 的协作

不需要任何额外胶水：`wifiBootConnectTask` 连上后，`WiFi.status()` 变 `WL_CONNECTED` 且 `localIP()` 非 0，`NetworkMonitor` 的下一次探测（`1s` 内）自然会把 `isUp()` 翻成 `true`，并通知所有监听器（包括 `WebSocketManager`）。一套职责、各管一段。

## 这个实现的关键点（考试常考）

1. **`kMaxAttempts = 3` + `for` 循环**：实现"循环多次尝试，失败 3 次后不再尝试"。
2. **单次超时 `kAttemptTimeoutMs`**：每次连接最多等 8s，不是无限等；超时未连上才计入一次失败。
3. **`WiFi.disconnect(false)` 清状态**：不带 `false`（关射频）是为了能立刻重试；不清的话有些固件会卡在 `CONNECTING` 不重发。
4. **全失败 `setAutoReconnect(false)`**：严格实现"不再尝试"——既关掉我们自己的循环，也关掉驱动层的后台自动重连。
   - *可选项*：若你希望"开机 3 次失败后，之后瞬时掉线仍让驱动自动重连"，把这行删掉即可。是否保留按产品需求定。
5. **后台任务 + `vTaskDelay(100)`**：等待期间让出 CPU，既不忙等烧 CPU、也喂了本任务的看门狗；主启动流程完全不被阻塞。
6. **`vTaskDelete(nullptr)` 收尾**：任务跑完自己删自己，不留僵尸任务。

## 容易踩的坑

- ❌ 在 `setup()` 里直接 `for + delay` 等连接 → 触发**任务看门狗**，设备重启。务必用后台任务（方案 B）。
- ❌ 把"连上"仅判成 `WiFi.status()==WL_CONNECTED` → L2 连上但没 IP 时 HTTP/WS 仍会失败。要和 `NetworkMonitor` 一致，**加上 `localIP()!=0.0.0.0`**。
- ❌ 重试前不 `disconnect` → 某些情况下会卡在旧状态不重发。
- ❌ 忘记 `vTaskDelete` → 任务栈常驻，多次开机累积泄漏（虽然本例每次开机只起一个，但养成习惯）。

---

## 一句话总结

> `NetworkMonitor` 把"网络探测"收敛到一个后台任务 + 单例，靠 `atomic` 状态 + 互斥锁监听器做到线程安全、无泄漏；开机重试则交给另一个**独立后台任务**循环最多 3 次连 Wi-Fi，失败即关自动重连——两者都用"后台任务 + 不阻塞主流程"的思路，避开了看门狗雷区。
