#pragma once

// ===========================================================================
// VoiceRecorderActivity.h — 语音转文字页(录音 → WAV 落 SD → 分段上传转写 → 结果查看)
// ---------------------------------------------------------------------------
// 【文件作用】
//   设置页新增"Voice to text"入口(位于 Transfer Methods 正下方)对应的功能页。
//   四屏状态机(552x768 竖屏, 复用 VRCodeActivity 的框架版式:
//   GUI.drawHeader 标题栏 + 内容区 + GUI.drawButtonHints 底部四键提示):
//     1) Connecting  —— 进入即用已存 Wi-Fi 凭据阻塞连接(屏中 Wi-Fi 造型 + SSID);
//     2) Idle        —— 待录页: 居中麦克风造型 + "Press RECORD to start";
//     3) Recording   —— 录音中: 标题栏动态计时, 状态行"seg N ready · KB",
//                       内容区为实时转写滚动文字(深色=已确认段, 本版 ASR 未接入前为空);
//     4) Saved       —— 录完确认: 时长/大小/段数 + WAV 路径 + 三项菜单(反色高亮);
//        Transcript  —— 结果分页查看(View transcript 进入, Save 存 .txt)。
//   录音管线复用 MicTestActivity 的 ADC 采集方案: GPIO1(ADC1_CH0) 模拟麦,
//   16kHz/16bit/mono, 每 100ms 一批自旋节拍采样并流式写 SD 的 WAV(占位头+录完回填)。
//   分段: 每 3 秒(kSegSamples)划一段, 录音主线程把该段 WAV move 进堆上 SegJob,
//   经 TaskWorker(pthread) POST 到 VoiceTranscriptionApi; 返回的文字由 loop 取回,
//   按提交顺序追加到 transcriptText_ 并即时刷屏; 失败段可从 SD 上的完整 WAV 重取重试。
//
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   "activities/Activity.h"  → Activity 基类(onEnter/onExit/loop/render/finish/
//                              requestUpdate/preventAutoSleep/skipLoopDelay 虚接口,
//                              以及受保护成员 renderer/mappedInput)。
//   <HalStorage.h>           → HalStorage 类(Storage 宏 = HalStorage::getInstance(),
//                              ready/openFileForWrite/remove)与 HalFile 类
//                              (write/seekSet/close/isOpen, 成员 wavFile_ 的类型)。
//   <string>                 → std::string(成员 transcriptText_/lines_ 的容器类型)。
//   <cstdint>                → uint8_t/uint32_t(状态机与采样计数类型)。
// ===========================================================================

#include "activities/Activity.h"

#include <HalStorage.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

class VoiceRecorderActivity final : public Activity {
 public:
  // 【作用】构造语音转文字页, 透传渲染器与输入映射给 Activity 基类。
  // 【入参】renderer —— 墨水屏渲染器; input —— 按键/触摸映射管理器。
  // 【返回值】无。
  explicit VoiceRecorderActivity(GfxRenderer& renderer, MappedInputManager& input)
      : Activity("VoiceRecorder", renderer, input) {}

  void onEnter() override;
  void onExit() override;
  // 【作用】状态机主循环: Connecting(阻塞连 Wi-Fi) → Idle(等 Record) → Recording(逐批采样) →
  //         Saved(三项菜单) → Transcript(分页查看)。
  void loop() override;
  void render(RenderLock&&) override;
  // 【作用】连接 Wi-Fi 与录音期间阻止系统自动休眠 —— 否则 power-off timer 会把
  //         阻塞连接或采样拦腰打断(Saved/Transcript 为阅读型页面, 允许休眠)。
  bool preventAutoSleep() override {
    return phase_ == Phase::Connecting || phase_ == Phase::Recording;
  }
  // 【作用】仅录音期间跳过 loop 间延时 —— 减少批次间空隙保证 16kHz 采样时间轴连续;
  //         其余阶段保留默认延时(约 100Hz), 避免空转占满 CPU。
  bool skipLoopDelay() override { return phase_ == Phase::Recording; }

 private:
  // 页面状态机: Connecting=进入后连已存 Wi-Fi / WifiFailed=连接失败(可 Retry) /
  // Idle=待录 / Recording=采样进行中 / Saved=录完确认菜单 / Transcript=转写结果分页。
  enum class Phase : uint8_t { Connecting, WifiFailed, Idle, Recording, Saved, Transcript };

  // ---- 采样参数(与 MicTestActivity 同源: GPIO1=ADC1_CH0 模拟麦) ----
  static constexpr uint32_t kSampleRate = 16000;             // 16kHz 语音采样率
  static constexpr uint32_t kSegSamples = kSampleRate * 3;   // 3 秒一段(实时转写分段粒度, 96KB/段)
  static constexpr uint32_t kMaxSamples = kSampleRate * 120; // 软上限 120 秒, 到点自动收尾
  static constexpr int kBatchSamples = (int)(kSampleRate / 10);  // 每批 100ms = 1600 样本
  static constexpr uint32_t kSampleIntervalUs = 1000000UL / kSampleRate;  // 62.5us/样本节拍
  static constexpr char kWavPath[] = "/voicetext_rec.wav";   // WAV 落盘路径(SD 根目录)
  static constexpr char kTxtPath[] = "/voicetext_rec.txt";   // Save 键写出的转写文本路径
  static constexpr int kMenuItems = 3;                       // Saved 页菜单项数

  // ---- 状态(loop 写、render 读; 均为对齐的 32 位以内标量, Xtensa 上无撕裂读) ----
  Phase phase_ = Phase::Connecting;
  HalFile wavFile_;               // 正在写的 WAV 文件句柄(流式写入)
  uint32_t samplesWritten_ = 0;   // 已落盘样本数(计时/分段/WAV data 大小都用它)
  int lastProgressSec_ = -1;      // 上次触发重绘的整秒数(每秒只刷一次屏)
  uint32_t segCount_ = 0;         // 已完整切出的 3 秒段数
  uint32_t lastSegCount_ = 0;     // 上次处理的段数(增量触发 onSegmentComplete)
  uint32_t failedSegCount_ = 0;   // 上传失败段数(Retry seg 键驱动)
  uint32_t doneSegCount_ = 0;     // 已收到转写文本的段数(状态行显示)
  uint32_t inFlightSegs_ = 0;     // 已提交 TaskWorker 未回收结果的段数(限流: ≤kMaxInFlight)
  uint32_t sessionId_ = 0;        // 会话序号: 防止上一轮残留的异步结果混进新一轮转写
  uint32_t tailPcmBytes_ = 0;     // 尾段(不足 3 秒)PCM 字节数, 供 Retry 从 WAV 精确取回
  bool wifiTried_ = false;        // Connecting 阶段是否已发起过连接(防重复阻塞调用)
  bool linesDirty_ = true;        // transcriptText_ 变更后需重算折行缓存
  int savedSel_ = 0;              // Saved 菜单选中项 0..2(0=View transcript)
  int page_ = 0;                  // Transcript 当前页 0-based
  int totalPages_ = 1;            // Transcript 总页数(进入该阶段时计算)
  int linesPerPage_ = 1;          // Transcript 每页行数(进入该阶段时计算)
  char ssidBuf_[33] = "";         // 连上的 SSID(Connecting 成功后从 WiFi.SSID() 拷入)
  char statusMsg_[96] = "";       // Idle 页错误行(SD 未就绪/建文件失败等原因, UI 英文)

  std::string transcriptText_;          // 累积转写文本(按段序号顺序拼接)
  std::vector<std::string> lines_;      // transcriptText_ 折行缓存(仅 linesDirty_ 时重算)

  // ---- 边录边传: 段任务全部在堆上, 不进 .dram0.bss ----
  static constexpr uint32_t kMaxInFlight = 2;   // 在途段上限(TaskWorker 单线程串行, 2 段足够流水线)

  // 单段上传任务。用 shared_ptr 让 pthread 与 Activity 共享所有权:
  // 用户中途退出时 Activity 销毁, 但 lambda 仍持有 job, pthread 只会写这个堆对象,
  // 绝不会回写已析构的 Activity —— 从根上消除 use-after-free。
  struct SegJob {
    uint32_t sessionId = 0;             // 提交时的会话号, loop 侧丢弃旧会话结果
    uint32_t segIndex = 0;              // 段序号(诊断/失败重传用)
    std::string wav;                    // 完整 WAV(44B 头 + PCM), 从 pendingWav_ move 进来
    std::string text;                   // pthread 写入的转写文本
    std::string error;                  // pthread 写入的失败原因(仅日志)
    int status = 0;                     // pthread 写入的 HTTP 状态/传输错误码
    bool ok = false;                    // pthread 写入的成败标志
    std::atomic<uint32_t> done{0};      // 最后写(release); loop 读(acquire)后才读上面字段
  };
  using SegJobPtr = std::shared_ptr<SegJob>;

  std::vector<SegJobPtr> inFlight_;     // 已提交、未回收的段(按提交顺序, 结果天然按序)
  std::vector<uint32_t> failedSegs_;    // 失败/因限流跳过的段号(Left=Retry seg 可重传)
  // 3 秒段 PCM 累积缓冲: 前 44 字节预留 WAV 头, 后面直接 append 采样;
  // 段满时原地补头再 move 给 TaskWorker, 全程零额外 96KB 拷贝。
  std::string pendingWav_;

  // 批次缓冲: 100ms × 16kHz = 1600 样本 × 2B = 3.2KB(成员随 Activity 堆实例分配, 不进 .dram0.bss)。
  int16_t batchBuf_[1600];

  // 【作用】开始录音: 前置检查(板型/SD)→ 打开 WAV → 写占位头 → 复位计数。
  // 【入参】无。
  // 【返回值】bool —— true=已开始采样; false=失败(原因写 statusMsg_, 停留 Idle 页)。
  bool startRecording();
  // 【作用】采一批样本(100ms): 62.5us/样本自旋节拍 analogRead(GPIO1), 12→16bit 转换后写盘。
  //         每批入口喂看门狗(与 MicTestActivity 同款)。
  // 【入参】无。
  // 【返回值】bool —— true=本批写盘成功; false=SD 写失败(调用方应收尾转 Saved)。
  bool recordBatch();
  // 【作用】收尾: seek 回头部回填真实 data 大小、关文件、打日志。
  // 【入参】无。【返回值】无。
  void finalizeRecording();
  // 【作用】每切满一个 3 秒段: 在 pendingWav_ 前 44 字节补 WAV 头, move 进 SegJob,
  //   提交给 TaskWorker(pthread) 上传; 在途段数 ≥ kMaxInFlight 时记入 failedSegs_ 供 Retry。
  // 【入参】无。【返回值】无。
  void onSegmentComplete();
  // 【作用】把一段 WAV(44B 头已就位)封装成 SegJob 并提交 TaskWorker。
  // 【入参】wav —— WAV 字节(move 进 job, 零拷贝); index —— 段序号。
  // 【返回值】bool —— true=已入队; false=队列满/提交失败(调用方记入失败表)。
  bool submitSegment(std::string&& wav, uint32_t index);
  // 【作用】给 pendingWav_ 前 44 字节原地补标准 PCM WAV 头(小端, 与文件版同参数);
  //   内部调用 .cpp 里的静态辅助函数 patchWavHeaderString(wav, dataBytes)。
  // 【入参】无。【返回值】无。
  void finalizeSegmentWav();
  // 【作用】loop 侧轮询 inFlight_, 把 pthread 完成的段文本按提交顺序拼进
  //   transcriptText_, 更新 doneSegCount_/failedSegCount_ 并触发重绘。
  // 【入参】无。【返回值】无。
  void drainSegmentResults();
  // 【作用】Stop/到点时把不足 3 秒的尾段也提交上传(若有采样), 保证尾段文字不丢。
  // 【入参】无。【返回值】无。
  void flushPendingSegment();
  // 【作用】Left=Retry seg: 从 SD 上完整 WAV 按段号取回 PCM, 重新提交失败段。
  // 【入参】无。【返回值】无。
  void retryFailedSegments();
  // 【作用】Transcript 页进入时计算每页行数与总页数(按 UI_12 行高与屏高)。
  // 【入参】无。【返回值】无。
  void computeTranscriptPages();
  // 【作用】Transcript 页 Save 键: 把 transcriptText_ 写到 kTxtPath(SD 根目录)。
  // 【入参】无。【返回值】无。
  void saveTranscript();
  // 【作用】用绘制原语画 Wi-Fi 造型(三层人字线 + 底部信号点; 1bpp 纯黑, 无灰度)。
  // 【入参】cx —— 水平中心 x; baseY —— 底部信号点的 y。
  // 【返回值】无(直接绘制)。
  void drawWifiGlyph(int cx, int baseY) const;
  // 【作用】用绘制原语画麦克风造型(胶囊头 + 支杆 + 底座; 1bpp 纯黑)。
  // 【入参】cx —— 水平中心 x; topY —— 胶囊头顶部 y。
  // 【返回值】无(直接绘制)。
  void drawMicIcon(int cx, int topY) const;
};
