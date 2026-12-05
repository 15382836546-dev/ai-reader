#pragma once

// 作用: 统一的"BLE 让位于 Wi-Fi"入口 —— 在启动 WebServer / 连 Wi-Fi 之前调用, 拆掉 NimBLE 栈,
//       把 BT 控制器占用的内部 SRAM(约 45KB)还给系统, 避免 BLE 与 Wi-Fi 共存时 DRAM 枯竭。
// 【为什么需要】实测两者共存时 DRAM 仅剩 free=9.4KB / largest=5.4KB, lwIP 发 /files(48916B) 时
//   发送窗口(TCP_SND_BUF=5744B)填满后收不到浏览器 ACK, 单次 lwip_send 阻塞 20s(见 2026-08-31 复盘)。
// 【为什么需要这一层编排·关键】两个 BLE 页(VRCodeActivity / SdFileBleActivity)各自持有【文件内静态】的
//   srv/svc/chr/cb 句柄。拆除必须由持有者自己归零, 否则指针悬空 -> 下次进页时 startBleStack() 的
//   `srv == nullptr` 守卫失效 -> 复用已释放对象 -> 崩溃。
//   故这里【不能直接 deinit】, 而是让两页各自"认领并拆除"(内部会先停广播、再断掉自己的所有 peer),
//   最后才兜底处理无人认领的残留栈。
// 【入参】tag -- 调用方标识, 仅用于日志(如 "WEB" / "CALIBRE"), 可为 nullptr。
// 【返回值】无。幂等: BLE 未初始化时为空操作, 可无条件调用。
void teardownBleForWifi(const char* tag);
