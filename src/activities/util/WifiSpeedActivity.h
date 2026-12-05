#pragma once

// =====================================================================================
// [2026-11-20] WifiSpeedActivity —— Wi-Fi 下载测速诊断页(仅诊断构建参与编译)
//   门控: platformio.ini [env:e39p1_logger] 的 build_flags -DLOG_WRITE_SDCARD=1;
//         其它 env 本文件整体编译为空, 不链入正常固件, 零开销、不影响正常环境。
//   入口: 串口 "CMD:WSPD [url]"(main.cpp 同宏门控分支) -> activityManager.replaceActivity 拉起本页。
//   作用: 同步 CloudBookDownloadActivity 的下载链路与日志形态, 对单个 URL(默认
//         https://cn.ai-reader.com.cn/upload/file/IMG_20180101_000113.jpg)做全量下载测速:
//         主线程解析 Wi-Fi 凭据 -> TaskWorker 连网 -> HttpDownloader::downloadToFileResume 下载,
//         每 500ms 打一行 [WSPD] 速度采样(串口), 结束把整场采样+汇总追加落盘 /wspd_log.log。
//   与 CloudBookDownloadActivity 的差异(刻意裁剪): 无云端列表/setTaskFinish 上报/断点记录文件,
//         单 URL 单轮; 每轮下载前删除目标文件(该主机对图片 URL 忽略 Range, 残留文件会让
//         416 分支短路成"秒完成", 污染测速)。
// =====================================================================================

#if defined(LOG_WRITE_SDCARD) && LOG_WRITE_SDCARD

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "activities/Activity.h"

class WifiSpeedActivity final : public Activity {
 public:
  // 【作用】构造测速页:url 为待测下载地址(空串时用 kDefaultUrl, 见 .cpp)。
  // 【入参】renderer/mappedInput — 透传基类;url — 下载 URL(按值拷贝, 内部持有)。
  // 【返回值】无(构造函数)。
  WifiSpeedActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string url);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool skipLoopDelay() override { return false; }
  // 下载进行中保持 CPU 全速(240MHz): TLS 与数据传输是 CPU 密集, 进 low-power 会慢 ~24×
  // (与 CloudBookDownloadActivity::preventAutoSleep 同理由)。
  bool preventAutoSleep() override;

 private:
  // 【作用】worker/UI 共享上下文: worker 只持有 shared_ptr(不引用 Activity this), Activity
  //         销毁也安全; 进度类字段 atomic(worker 写 / render 读, 跨线程无锁)。
  struct SpeedState;

  // 【作用】worker 入口(静态): 连网 -> 删旧目标文件 -> 全量下载 -> 采样/汇总 -> 落盘 /wspd_log.log。
  // 【入参】arg — std::shared_ptr<SpeedState>*（堆上, worker 接管）。
  // 【返回值】nullptr。
  static void* workerEntry(void* arg);

  // 【作用】把 SpeedState 提交到开机常驻的 TaskWorker 线程(与 CloudBookDownloadActivity::spawnWorker
  //         同款: 栈 16KB 开机已分配, 不存在运行时 pthread_create 碎片问题)。
  // 【入参】无。【返回值】无。
  void spawnWorker();

  std::shared_ptr<SpeedState> st_;  // 共享上下文(onEnter 建好, worker/UI 共享)
  std::string url_;                 // 本轮待测 URL(构造时拷入)

  // UI 节流: phase 变档或进度跨过 10% 台阶才 requestUpdate(baseless 下每次重绘都是全刷,
  // 节流可把一次 1.3MB 下载的重绘次数控制在 ~10 次)。
  int lastDrawnPhase_ = -1;
  int lastDrawnPct10_ = -1;
};

#endif  // LOG_WRITE_SDCARD
