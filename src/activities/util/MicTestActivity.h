#pragma once

// ===========================================================================
// MicTestActivity.h — 麦克风测试页(模拟麦 ADC 采样 → WAV 落 SD 卡)
// ---------------------------------------------------------------------------
// 【文件作用】
//   参考 e39p1 ESP-IDF 测试工程 main/src/mic_test.cpp 移植的产测/诊断页:
//   对 e39p1 板上的模拟麦克风(IO1_MIC_ADC → GPIO1 → ADC1_CH0)以 16kHz 采样 5 秒,
//   统计原始码值 min/max/avg/swing(判断麦是否活着/灵敏度), 并把 16-bit PCM
//   流式写成 /mic_test.wav 存到 SD 卡根目录, 供拔卡后在 PC 上回放核对。
//   与参考工程的差异(有意为之):
//     ① 不攒 80000 样本(160KB)大缓冲 —— 本机 DRAM 仅 ~300KB(无 PSRAM),
//        改为每 100ms 一批(1600 样本=3.2KB)直接 fwrite 到 SD, 内存占用恒定;
//     ② WAV 头先写占位 0, 录完 seekSet(0) 回填真实 data 大小(流式写法标准做法);
//     ③ 采样跑在 Activity loop()(loopTask)里按批次推进, 每批喂看门狗,
//        不用 vTaskDelay 挂起(与参考工程 50 批 × 100ms 的批处理思路一致)。
//     ④ 交互流程改为"自动模式": 进入界面即进入 Countdown 倒计时 3 秒(显示倒数与进度条,
//        期间可 Back 退出), 倒计时结束自动 startRecording() 录满 5 秒转 Done, 不再等按键。
//   触发方式: 串口 CMD:MIC(main.cpp handleSerialCmd 里 pushActivity 压栈进入)。
//
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   "activities/Activity.h"  → Activity 基类(onEnter/onExit/loop/render/finish/
//                              requestUpdate/preventAutoSleep/skipLoopDelay 虚接口)。
//   <HalStorage.h>           → HalStorage 类(Storage 宏 = HalStorage::getInstance(),
//                              openFileForWrite/ready)与 HalFile 类(write/seekSet/close,
//                              本类成员 wavFile 的类型)。
// ===========================================================================

#include "activities/Activity.h"

#include <HalStorage.h>

class MicTestActivity final : public Activity {
 public:
  // 【作用】构造麦克风测试页, 透传渲染器与输入映射给 Activity 基类。
  // 【入参】renderer —— 墨水屏渲染器; input —— 按键/触摸映射管理器。
  // 【返回值】无。
  explicit MicTestActivity(GfxRenderer& renderer, MappedInputManager& input)
      : Activity("MicTestActivity", renderer, input) {}

  void onEnter() override;
  void onExit() override;
  // 【作用】状态机主循环: Countdown(打开页后等 3s) → Recording(每轮采一批) → Done(显示统计)。
  void loop() override;
  void render(RenderLock&&) override;
  // 【作用】倒计时与录音期间阻止系统自动休眠 —— 否则 power-off timer 到点会把采样拦腰打断。
  bool preventAutoSleep() override {
    return phase_ == Phase::Countdown || phase_ == Phase::Recording;
  }
  // 【作用】仅录音期间跳过 loop 间延时 —— 减少批次之间的空隙, 保证采样时间轴连续;
  //         倒计时期间保留默认延时, 避免 3s 空转占满 CPU。
  bool skipLoopDelay() override { return phase_ == Phase::Recording; }

 private:
  // 页面状态机: Countdown=打开后倒计时 3s / Recording=采样进行中 / Done=已完成(含出错)。
  enum class Phase : uint8_t { Countdown, Recording, Done };

  // ---- 录音上下文(loop 写、render 读; 均为对齐的 32 位以内标量, Xtensa 上无撕裂读) ----
  Phase phase_ = Phase::Countdown;
  HalFile wavFile_;           // 正在写的 WAV 文件句柄(流式写入)
  uint32_t samplesWritten_ = 0;  // 已落盘样本数(进度与 WAV data 大小都用它)
  int rawMin_ = 4095;            // 原始 12-bit 码值统计下限
  int rawMax_ = 0;               // 原始 12-bit 码值统计上限
  int64_t rawSum_ = 0;           // 原始码值累加和(算平均用)
  int lastProgressSec_ = -1;     // 上次触发重绘时的整秒数(每秒只刷一次屏)
  uint32_t countdownStartMs_ = 0;  // 进入 Countdown 时的 millis() 基准, 用于 3s 倒计时判定
  int lastCountdownSec_ = -1;      // 上次触发重绘时的倒计时整秒数(每秒只刷一次屏)
  bool saved_ = false;           // Done 时: WAV 是否已完整落盘
  char statusLine_[96] = "";     // Done 时显示的结果/错误行(UI 英文)

  // 批次缓冲: 100ms × 16kHz = 1600 样本 × 2B = 3.2KB(成员而非堆, 随 Activity 生命周期)。
  int16_t batchBuf_[1600];

  // 【作用】开始录音: 打开/覆盖 SD 根目录 WAV 文件并写占位头, 复位统计。
  // 【入参】无。
  // 【返回值】bool —— true=文件打开成功可开始采样; false=失败(失败原因已写 statusLine_)。
  bool startRecording();
  // 【作用】采一批样本(100ms): 按 62.5us/样本节拍 analogRead GPIO1, 统计 min/max/sum,
  //         转 16-bit PCM 后立即写盘。每批入口喂一次看门狗。
  // 【入参】无。
  // 【返回值】bool —— true=本批写入成功; false=SD 写失败(调用方应结束录音)。
  bool recordBatch();
  // 【作用】收尾: seek 回文件头回填真实 data 大小, 关文件, 汇总统计并打日志。
  // 【入参】无。
  // 【返回值】无。
  void finalizeRecording();
};
