#include "VoiceRecorderActivity.h"

// ===========================================================================
// VoiceRecorderActivity.cpp —— 语音转文字页实现(录音 → WAV 落 SD → 分段转写 → 结果)
// ---------------------------------------------------------------------------
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   "VoiceRecorderActivity.h" → 本类声明(见该文件头注释)。
//   <Arduino.h>               → analogRead(读 ADC 原始码值)/micros()(微秒节拍)/
//                               millis()/snprintf 底层声明/WiFi.SSID()(经 WiFi.h)。
//   <WiFi.h>                  → WiFi 类(SSID(): 取当前连接的 SSID, 填 ssidBuf_ 显示)。
//   <BoardConfig.h>           → BoardConfig::isE39P1()(判定板型是否带 GPIO1 模拟麦)。
//   <GfxRenderer.h>           → GfxRenderer 渲染器(clearScreen/drawText/drawCenteredText/
//                               fillRect/drawRect/drawRoundedRect/drawLine/wrappedText/
//                               getLineHeight/displayBuffer/getScreenWidth)。
//   <I18n.h>                  → tr()(按当前语言取文案)与 I18N 单例。
//   <Logging.h>               → LOG_INF/LOG_ERR(串口日志宏)。
//   "network/WifiReconnect.h" → wifiRequestActive()(取消延迟关闭)/
//                               connectSavedWifiBlocking(tag,timeoutMs)(已存凭据阻塞连网)/
//                               wifiScheduleDeferredOff(ms)(退出后延迟关射频)。
//   "components/UITheme.h"    → UITheme::getInstance().getMetrics()(版面度量)与
//                               GUI 宏(getTheme().drawHeader/drawButtonHints)。
//   "fontIds.h"               → NOTOSANS_14_FONT_ID(标题/强调)/UI_12_FONT_ID(正文)。
//   "I18nKeys.h"              → StrId 枚举(gen_i18n.py 自动生成; 本页文案键为 STR_VOICE_TO_TEXT
//                               等 22 个, 见 yaml 末尾 Voice to text 段)。
//   "util/TaskWatchdog.h"     → resetTaskWatchdogIfSubscribed()(采样批次内喂 TWDT)。
//   "network/TaskWorker.h"    → TaskWorker::instance().submit(fn)(常驻 pthread, 承接 HTTPS 段上传;
//                               绝不用 xTaskCreate —— wolfSSL 依赖 pthread-local-storage)。
//   "network/VoiceTranscriptionApi.h" → VoiceTranscriptionApi::transcribeSegment(wav)/Result
//                               (唯一的"上传 WAV → 取回文字"出入口, 服务端接口在此替换)。
//   <atomic>                  → std::atomic<uint32_t>(pthread → loop 单次写入的 release/acquire 握手)。
//   <memory>                  → std::make_shared/std::shared_ptr(SegJob 跨线程共享所有权)。
//   <cstdlib>                 → (本文件用 std::string 传文本, 无需手工 free; 保留供后续扩展)。
// ===========================================================================

#include <Arduino.h>
#include <WiFi.h>
#include <BoardConfig.h>
#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <utility>

#include "components/UITheme.h"
#include "fontIds.h"
#include "I18nKeys.h"
#include "network/TaskWorker.h"
#include "network/VoiceTranscriptionApi.h"
#include "network/WifiReconnect.h"
#include "util/TaskWatchdog.h"

const char* const TAG = "VoiceTx";

// 【作用】把 44 字节标准 WAV 头写入文件(与 MicTestActivity 同实现)。
//         直接按小端内存序写多字节字段(Xtensa 即小端)。
// 【入参】f         —— 目标文件(已打开、可写);
//         dataBytes —— PCM 数据字节数(采样前传 0 占位, 录完回填真实值)。
// 【返回值】无。
static void writeWavHeader(HalFile& f, uint32_t dataBytes) {
  const uint32_t riffSize = 36 + dataBytes;  // RIFF 块总长(不含自身 8B 头)
  const uint32_t fmtSize = 16;               // fmt 子块固定 16B
  const uint16_t audioFmt = 1;               // 1 = PCM(无压缩)
  const uint16_t numCh = 1;                  // 单声道
  const uint32_t sampleRate = 16000;         // 与 kSampleRate 一致
  const uint32_t byteRate = 16000 * 2;       // 16-bit × 单声道 → 32000 B/s
  const uint16_t blockAlign = 2;             // 每样本块 2 字节
  const uint16_t bits = 16;                  // 量化位深
  f.write("RIFF", 4);
  f.write(&riffSize, 4);
  f.write("WAVE", 4);
  f.write("fmt ", 4);
  f.write(&fmtSize, 4);
  f.write(&audioFmt, 2);
  f.write(&numCh, 2);
  f.write(&sampleRate, 4);
  f.write(&byteRate, 4);
  f.write(&blockAlign, 2);
  f.write(&bits, 2);
  f.write("data", 4);
  f.write(&dataBytes, 4);
}

// 【作用】给 std::string 版 WAV 的前 44 字节写标准 PCM 头, 参数与 writeWavHeader 完全相同。
//   段上传走"预留 44B 头 → 后面直接 append PCM → 原地补头 → move 进任务"路径,
//   避免先生成 PCM 再拷一份带头的 WAV(96KB×2 会挤爆无 PSRAM 板)。
// 【入参】wav —— 目标串(调用方保证 size≥44); dataBytes —— PCM 字节数。
// 【返回值】无。
static void patchWavHeaderString(std::string& wav, uint32_t dataBytes) {
  std::string h;
  h.reserve(44);
  // 小端写入辅助: 低位字节在前(Xtensa 本身就是小端, 但显式拆字节与文件版语义一致)。
  const auto put16 = [&h](uint16_t v) {
    h.push_back(static_cast<char>(v & 0xff));
    h.push_back(static_cast<char>((v >> 8) & 0xff));
  };
  const auto put32 = [&h](uint32_t v) {
    for (int shift = 0; shift < 32; shift += 8) {
      h.push_back(static_cast<char>((v >> shift) & 0xff));
    }
  };
  h.append("RIFF", 4);
  put32(36 + dataBytes);  // RIFF 块长 = 36 + PCM 字节
  h.append("WAVE", 4);
  h.append("fmt ", 4);
  put32(16);      // fmt 子块固定 16 字节
  put16(1);       // PCM 无压缩
  put16(1);       // 单声道
  put32(16000);   // 与 kSampleRate 一致
  put32(32000);   // byteRate = 16000 × 2B
  put16(2);       // blockAlign = 每样本 2 字节
  put16(16);      // 量化位深
  h.append("data", 4);
  put32(dataBytes);
  wav.replace(0, 44, h);  // 原地替换头, 长度不变(44B), 不触发 PCM 区拷贝
}

void VoiceRecorderActivity::onEnter() {
  Activity::onEnter();
  // 复位状态: 每次进入都从"连接 Wi-Fi"起(反复进出重置全会话)。
  phase_ = Phase::Connecting;
  wifiTried_ = false;
  samplesWritten_ = 0;
  segCount_ = 0;
  lastSegCount_ = 0;
  failedSegCount_ = 0;
  doneSegCount_ = 0;
  inFlightSegs_ = 0;
  tailPcmBytes_ = 0;
  ++sessionId_;  // 旧会话的异步结果即使迟到也会被 drain 丢弃
  inFlight_.clear();
  failedSegs_.clear();
  pendingWav_.clear();
  pendingWav_.shrink_to_fit();  // 退出后交还 96KB, 不占着堆等下一轮
  lastProgressSec_ = -1;
  savedSel_ = 0;
  page_ = 0;
  totalPages_ = 1;
  linesPerPage_ = 1;
  ssidBuf_[0] = '\0';
  statusMsg_[0] = '\0';
  transcriptText_.clear();
  lines_.clear();
  linesDirty_ = true;
  requestUpdate();
}

void VoiceRecorderActivity::onExit() {
  // 作用: 兜底关闭可能仍打开的 WAV 句柄(防"录音中异常退出"句柄泄漏)。
  if (wavFile_.isOpen()) {
    wavFile_.close();
  }
  // 作用: wifiScheduleDeferredOff(30000) —— 排定 30 秒宽限期后关 Wi-Fi 射频;
  //   宽限期内再次进入本页会由 wifiRequestActive() 取消, 避免"退出→秒进"反复开关射频。
  wifiScheduleDeferredOff(30000);
  Activity::onExit();
}

// 【作用】开始录音: 前置检查(板型/SD)→ 打开 WAV → 写占位头 → 复位计数。
// 【入参】无。
// 【返回值】bool —— true=已开始; false=失败(原因已写 statusMsg_, 停留 Idle 显示)。
bool VoiceRecorderActivity::startRecording() {
  // 作用: BoardConfig::isE39P1() 判定板型 —— GPIO1 模拟麦是 e39p1 专属接线。
  if (!BoardConfig::isE39P1()) {
    snprintf(statusMsg_, sizeof(statusMsg_), "%s", tr(STR_UNSUPPORTED_BOARD));
    return false;
  }
  // 作用: Storage.ready() 复用 setup 阶段已挂载的全局 Storage, 未插卡时报错。
  if (!Storage.ready()) {
    snprintf(statusMsg_, sizeof(statusMsg_), "%s", tr(STR_SD_NOT_READY));
    return false;
  }
  // 作用: openFileForWrite(moduleName, path, file) 以截断方式建/覆盖 WAV 文件。
  if (!Storage.openFileForWrite(TAG, kWavPath, wavFile_)) {
    snprintf(statusMsg_, sizeof(statusMsg_), tr(STR_MIC_CANNOT_CREATE), kWavPath);
    return false;
  }
  // 作用: 先写 data 长度为 0 的占位头占住前 44 字节, 录完由 finalizeRecording() 回填。
  writeWavHeader(wavFile_, 0);
  samplesWritten_ = 0;
  segCount_ = 0;
  lastSegCount_ = 0;
  failedSegCount_ = 0;
  doneSegCount_ = 0;
  inFlightSegs_ = 0;
  tailPcmBytes_ = 0;
  ++sessionId_;  // Re-record 也算新会话: 上一轮在途结果不可混入新一轮
  inFlight_.clear();
  failedSegs_.clear();
  // 预留 44B WAV 头 + 一个完整段的容量: 之后 append PCM 不再重分配/搬移 96KB。
  pendingWav_.assign(44, '\0');
  pendingWav_.reserve(44 + (size_t)kSegSamples * 2);
  lastProgressSec_ = -1;
  LOG_INF(TAG, "recording to %s @ %uHz ...", kWavPath, (unsigned)kSampleRate);
  return true;
}

// 【作用】采一批样本(100ms): 自旋节拍到 62.5us/样本, analogRead 原始码,
//         减中点去直流、左移放大到 16-bit 后立即写盘(与 MicTestActivity 同源)。
// 【返回值】bool —— true=本批成功; false=SD 写失败(应中止录音)。
bool VoiceRecorderActivity::recordBatch() {
  // 作用: 喂任务看门狗 —— 采样批次是 loopTask 上的忙等循环(最长 100ms), 按项目铁律逐批续期。
  resetTaskWatchdogIfSubscribed();

  const uint32_t remain = kMaxSamples - samplesWritten_;
  const int n = (remain < (uint32_t)kBatchSamples) ? (int)remain : kBatchSamples;
  uint32_t nextUs = micros();
  for (int i = 0; i < n; ++i) {
    while ((int32_t)(micros() - nextUs) < 0) {
      // 空转等节拍(单次最长 62.5us)
    }
    nextUs += kSampleIntervalUs;
    // 作用: analogRead(GPIO1) 读 ADC1_CH0 原始 12-bit 码值(0~4095), 麦偏置约在半量程。
    const int raw = analogRead(1);
    // 12→16bit: 减中点 2048 去直流, 左移 3 位放大到 16-bit 满摆幅(与 MicTestActivity 一致)。
    batchBuf_[i] = (int16_t)((raw - 2048) << 3);
  }
  // 立即落盘: 本批 n 样本 × 2B。写失败(卡拔出/满)即返回 false 让上层收尾。
  const size_t bytes = (size_t)n * 2;
  if (wavFile_.write(batchBuf_, bytes) != bytes) {
    return false;
  }
  // 旁路同步喂段缓冲: 只有真正落盘成功的采样才进上传队列, 确保"SD 是事实来源"。
  // 前 44 字节是预留的 WAV 头, 段满时原地补头即可 move 给 TaskWorker(零额外拷贝)。
  pendingWav_.append(reinterpret_cast<const char*>(batchBuf_), bytes);
  samplesWritten_ += n;
  return true;
}

// 【作用】收尾: seek 回文件头回填真实 data 大小、关文件、打日志。
// 【入参】无。【返回值】无。
void VoiceRecorderActivity::finalizeRecording() {
  // 收尾前先把不足 3 秒的尾段也交出去上传(内部自行判空/限流), 防止尾巴文字丢失。
  flushPendingSegment();
  const uint32_t dataBytes = samplesWritten_ * 2;
  // 作用: seekSet(0) 回到文件头重写 44B 头, 把占位的 dataBytes=0 换成真实值(流式 WAV 标准做法)。
  if (wavFile_.isOpen()) {
    if (wavFile_.seekSet(0)) {
      writeWavHeader(wavFile_, dataBytes);
    }
    wavFile_.close();
  }
  LOG_INF(TAG, "finalized: %s (%u bytes, %u segs)", kWavPath, (unsigned)(44 + dataBytes),
          (unsigned)segCount_);
}

// 【作用】每切满一个 3 秒段的回调: 把 pendingWav_ 里的 PCM 原地补 44B 头后 move 进 SegJob,
//   交常驻 pthread 上传; 在途满 kMaxInFlight 时不上传但记入失败表, 留待 Left=Retry 补传。
// 【入参】无。【返回值】无。
void VoiceRecorderActivity::onSegmentComplete() {
  const size_t pcmBytes = (size_t)kSegSamples * 2;
  if (pendingWav_.size() < 44 + pcmBytes) return;  // 防御: 采样不足一段不该进这里

  const uint32_t index = segCount_ - 1;  // segCount_ 此时已含刚切出的段, 0-based 段号
  const auto markFailed = [this, index]() {
    if (std::find(failedSegs_.begin(), failedSegs_.end(), index) == failedSegs_.end()) {
      failedSegs_.push_back(index);
      ++failedSegCount_;
    }
    LOG_INF(TAG, "seg %u upload deferred (inFlight=%u)", (unsigned)index,
            (unsigned)inFlightSegs_);
  };

  if (inFlightSegs_ >= kMaxInFlight) {
    // 限流: 不搬 96KB, resize(44) 直接丢掉 PCM 但保留容量; WAV 已在 SD 上, 可 Retry。
    markFailed();
    pendingWav_.resize(44);
    return;
  }
  finalizeSegmentWav();                  // 原地补 44B WAV 头
  std::string wav = std::move(pendingWav_);
  // 立即复位段缓冲: 之后 append 的采样要落进新串, 不能写进已交出去的那份 WAV。
  pendingWav_.assign(44, '\0');
  pendingWav_.reserve(44 + pcmBytes);

  // 入队失败(队列满): 同上记入失败表, 下次 Left=Retry 从 SD 补传。
  if (!submitSegment(std::move(wav), index)) markFailed();
}

// 【作用】把当前 pendingWav_ 封装成 SegJob 提交 TaskWorker(pthread) —— 边录边传的核心提交点。
//   lambda 按值捕获 shared_ptr<SegJob>: Activity 即使被销毁, pthread 也只写堆上 job,
//   不会回写 this; done 用 release 存储, loop 侧 acquire 读取后才能读其余字段。
// 【入参】wav —— 完整 WAV 字节(move 进 job, 零拷贝); index —— 段序号。
// 【返回值】bool —— true=已入队; false=队列满/提交失败(wav 随 lambda 析构自动释放)。
bool VoiceRecorderActivity::submitSegment(std::string&& wav, uint32_t index) {
  auto job = std::make_shared<SegJob>();
  job->sessionId = sessionId_;
  job->segIndex = index;
  job->wav = std::move(wav);
  const SegJobPtr keep = job;

  // 作用: TaskWorker::instance().submit(fn) -> bool —— 把阻塞 HTTPS 交常驻 pthread;
  //   fn 在调用方栈构造并被复制进静态队列, 捕获的 shared_ptr 保证 job 存活到执行完成。
  if (!TaskWorker::instance().submit([keep]() {
        // 作用: VoiceTranscriptionApi::transcribeSegment(wav) -> Result ——
        //   把一段 WAV POST 到服务端并解析出文字; 必须在 pthread 上下文(HTTPS 铁律)。
        const VoiceTranscriptionApi::Result r = VoiceTranscriptionApi::transcribeSegment(keep->wav);
        keep->ok = r.ok;
        keep->status = r.httpStatus;
        keep->text = std::move(r.text);
        keep->error = std::move(r.error);
        // 作用: store(release) —— 最后一个写, 与 loop 侧 load(acquire) 配对,
        //   保证上面所有字段对 loop 可见(无数据竞争)。
        keep->done.store(1, std::memory_order_release);
      })) {
    LOG_ERR(TAG, "upload queue full, seg %u will be retried", (unsigned)index);
    return false;
  }
  inFlight_.push_back(std::move(job));
  ++inFlightSegs_;
  return true;
}

// 【作用】原地补写 pendingWav_ 前 44 字节的 WAV 头(dataBytes = 当前 PCM 字节数)。
// 【入参】无。【返回值】无。
void VoiceRecorderActivity::finalizeSegmentWav() {
  if (pendingWav_.size() < 44) return;
  patchWavHeaderString(pendingWav_, static_cast<uint32_t>(pendingWav_.size() - 44));
}

// 【作用】loop 侧轮询 inFlight_, 回收 pthread 已完成的段: 成功文本按提交顺序追加到
//   transcriptText_(换行分段), 失败段号入表; 每个新文本都请求重绘(边录边显示)。
//   TaskWorker 是单线程 FIFO, vector 顺序即提交顺序, 无需额外排序。
// 【入参】无。【返回值】无。
void VoiceRecorderActivity::drainSegmentResults() {
  bool changed = false;
  for (auto it = inFlight_.begin(); it != inFlight_.end();) {
    const SegJobPtr& job = *it;
    // 作用: load(acquire) —— 与 worker 的 store(release) 配对, 看到 1 才能读 text/ok/status。
    if (job->done.load(std::memory_order_acquire) == 0) {
      ++it;
      continue;
    }
    if (job->sessionId != sessionId_) {
      // 上一轮录音的迟到结果: 直接丢弃, 不污染当前 transcript。
      LOG_INF(TAG, "drop stale seg %u (session %u != %u)", (unsigned)job->segIndex,
              (unsigned)job->sessionId, (unsigned)sessionId_);
    } else if (job->ok && !job->text.empty()) {
      if (!transcriptText_.empty()) transcriptText_ += '\n';
      transcriptText_ += job->text;
      ++doneSegCount_;
      linesDirty_ = true;
      changed = true;
      LOG_INF(TAG, "seg %u text appended (%u chars)", (unsigned)job->segIndex,
              (unsigned)job->text.size());
    } else {
      if (std::find(failedSegs_.begin(), failedSegs_.end(), job->segIndex) == failedSegs_.end()) {
        failedSegs_.push_back(job->segIndex);
        ++failedSegCount_;
      }
      LOG_ERR(TAG, "seg %u transcribe failed: status=%d %s", (unsigned)job->segIndex,
              job->status, job->error.c_str());
      changed = true;  // 失败段会让底部出现 Retry seg 提示, 需重绘
    }
    it = inFlight_.erase(it);
    --inFlightSegs_;
  }
  if (changed) {
    // 若结果在 Transcript 页才迟到, 必须重算折行与页数, 否则新文字不会出现在当前页。
    if (phase_ == Phase::Transcript) computeTranscriptPages();
    requestUpdate();
  }
}

// 【作用】Stop/120s 到点时把不足 3 秒的尾段补头后提交上传, 保证尾段文字不丢。
// 【入参】无。【返回值】无。
void VoiceRecorderActivity::flushPendingSegment() {
  if (pendingWav_.size() <= 44) return;  // 先判长度, 避免下面的无符号减法下溢
  const size_t pcmBytes = pendingWav_.size() - 44;
  if (pcmBytes == 0) return;

  tailPcmBytes_ = (uint32_t)pcmBytes;  // 记下来, Retry 时从 WAV 精确取回这一段
  const uint32_t index = segCount_;    // 完整段占了 0..segCount_-1, 尾段排在后面
  if (inFlightSegs_ < kMaxInFlight) {
    finalizeSegmentWav();
    std::string wav = std::move(pendingWav_);
    if (submitSegment(std::move(wav), index)) {
      LOG_INF(TAG, "tail seg %u submitted (%u bytes PCM)", (unsigned)index, (unsigned)pcmBytes);
    } else if (std::find(failedSegs_.begin(), failedSegs_.end(), index) == failedSegs_.end()) {
      failedSegs_.push_back(index);
      ++failedSegCount_;
    }
  } else if (std::find(failedSegs_.begin(), failedSegs_.end(), index) == failedSegs_.end()) {
    failedSegs_.push_back(index);
    ++failedSegCount_;
    LOG_INF(TAG, "tail seg %u deferred (inFlight=%u)", (unsigned)index, (unsigned)inFlightSegs_);
  }
  pendingWav_.assign(44, '\0');
  pendingWav_.reserve(44 + (size_t)kSegSamples * 2);
}

// 【作用】Left=Retry seg: 从 SD 上的完整 WAV 按段号切出 PCM(不再另存分段文件),
//   补 44B 头后重新提交; 仍失败的段留在表里, 可再次重试。
// 【入参】无。【返回值】无。
void VoiceRecorderActivity::retryFailedSegments() {
  if (failedSegs_.empty() || !Storage.ready()) return;
  // 作用: flush() —— 录音中重试时 wavFile_ 仍开着, 先把 SdFat 缓存里的 PCM 刷进卡,
  //   否则另一个读句柄可能读到尚未落盘的旧数据(刚切完的段尤其明显)。
  if (wavFile_.isOpen()) wavFile_.flush();
  HalFile wav;
  // 作用: openFileForRead(module, path, file) —— 打开已录完的完整 WAV(此时录制已停,
  //   wavFile_ 已 close, 不会有并发写)。
  if (!Storage.openFileForRead(TAG, kWavPath, wav)) {
    LOG_ERR(TAG, "retry: cannot open %s", kWavPath);
    return;
  }
  std::vector<uint32_t> remaining;
  for (uint32_t idx : failedSegs_) {
    if (inFlightSegs_ >= kMaxInFlight) {
      remaining.push_back(idx);
      continue;
    }
    const uint32_t pcmBytes = (idx < segCount_) ? (uint32_t)kSegSamples * 2 : tailPcmBytes_;
    if (pcmBytes == 0) continue;  // 无有效数据, 直接丢弃该失败项
    std::string segment(44 + pcmBytes, '\0');
    // 作用: seekSet(offset) + read(buf, count) —— 从完整 WAV 的 data 区按段号取原始 PCM;
    //   offset = 44(头) + idx × 3s × 2B/样本。
    const size_t offset = 44 + (size_t)idx * (size_t)kSegSamples * 2;
    if (!wav.seekSet(offset) || wav.read(&segment[44], pcmBytes) != (int)pcmBytes) {
      LOG_ERR(TAG, "retry seg %u: read %s+%u failed", (unsigned)idx, kWavPath, (unsigned)offset);
      remaining.push_back(idx);
      continue;
    }
    patchWavHeaderString(segment, pcmBytes);
    if (!submitSegment(std::move(segment), idx)) remaining.push_back(idx);
  }
  wav.close();
  failedSegs_ = std::move(remaining);
  failedSegCount_ = (uint32_t)failedSegs_.size();
  requestUpdate();
}

// 【作用】Transcript 页进入时计算每页行数与总页数(按 UI_12 行高与屏高)。
// 【入参】无。【返回值】无。
void VoiceRecorderActivity::computeTranscriptPages() {
  const auto metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int contentWidth = pageWidth - metrics.contentSidePadding * 2;
  // 作用: wrappedText(font, text, maxWidth, maxLines) —— 按词/CJK 逐字折行, 返回行向量。
  //   折行统一在 loop 侧重算(linesDirty_ 置位时), render 只读缓存, 避免跨任务并发写 lines_。
  if (linesDirty_) {
    const auto m = UITheme::getInstance().getMetrics();
    const int w = renderer.getScreenWidth() - m.contentSidePadding * 2;
    lines_ = renderer.wrappedText(UI_12_FONT_ID, transcriptText_.c_str(), w, 128);
    linesDirty_ = false;
  }
  const int hintsTop = renderer.getScreenHeight() - metrics.buttonHintsHeight;
  const int contentTop = metrics.topPadding + metrics.headerHeight + 16;
  const int lineH = renderer.getLineHeight(UI_12_FONT_ID);
  const int avail = hintsTop - contentTop - 8;
  linesPerPage_ = (avail > 0) ? avail / lineH : 1;
  if (linesPerPage_ < 1) linesPerPage_ = 1;
  totalPages_ = (int)((lines_.size() + linesPerPage_ - 1) / linesPerPage_);
  if (totalPages_ < 1) totalPages_ = 1;
  if (page_ >= totalPages_) page_ = totalPages_ - 1;
}

// 【作用】Transcript 页 Save 键: 把 transcriptText_ 写到 kTxtPath(SD 根目录)。
// 【入参】无。【返回值】无。
void VoiceRecorderActivity::saveTranscript() {
  if (transcriptText_.empty()) return;
  if (!Storage.ready()) return;
  HalFile txt;
  // 作用: openFileForWrite 以截断方式建/覆盖 .txt 文件; 失败仅记日志(结果页停留)。
  if (Storage.openFileForWrite(TAG, kTxtPath, txt)) {
    txt.write(transcriptText_.data(), transcriptText_.size());
    txt.close();
    LOG_INF(TAG, "transcript saved: %s (%u bytes)", kTxtPath, (unsigned)transcriptText_.size());
  } else {
    LOG_ERR(TAG, "cannot create %s", kTxtPath);
  }
}

// 【作用】用绘制原语画 Wi-Fi 造型(三层人字线 + 底部信号点; 1bpp 纯黑, 无灰度)。
// 【入参】cx —— 水平中心 x; baseY —— 底部信号点的 y。
// 【返回值】无(直接绘制到 renderer)。
void VoiceRecorderActivity::drawWifiGlyph(int cx, int baseY) const {
  // 三层人字线: 顶点在上方, 两腿向下张开, 半宽逐层加大(近似扇形弧)。
  for (int i = 0; i < 3; ++i) {
    const int apexY = baseY - 14 - i * 14;  // 顶点逐层上移
    const int halfW = 12 + i * 12;          // 腿张开半宽逐层加大
    const int legY = apexY + 10;            // 腿末端相对顶点下移
    renderer.drawLine(cx - halfW, legY, cx, apexY, true);
    renderer.drawLine(cx, apexY, cx + halfW, legY, true);
  }
  renderer.fillRect(cx - 3, baseY, 6, 6, true);  // 底部信号点(实心小方块)
}

// 【作用】用绘制原语画麦克风造型(胶囊头 + 支杆 + 底座; 1bpp 纯黑)。
// 【入参】cx —— 水平中心 x; topY —— 胶囊头顶部 y。
// 【返回值】无(直接绘制到 renderer)。
void VoiceRecorderActivity::drawMicIcon(int cx, int topY) const {
  // 作用: drawRoundedRect(x,y,w,h,lineWidth,cornerRadius,state) —— 36x60 r18 圆角矩形近似胶囊。
  renderer.drawRoundedRect(cx - 18, topY, 36, 60, 2, 18, true);
  renderer.drawLine(cx, topY + 60, cx, topY + 74, true);             // 支杆
  renderer.drawLine(cx - 16, topY + 74, cx + 16, topY + 74, true);   // 底座横线
}

void VoiceRecorderActivity::loop() {
  // 每个阶段都先回收一次 pthread 结果: 录完后仍有在途段时, Saved/Transcript 页也会
  // 继续把迟到的文字补进 transcriptText_ 并重绘(而不是只在 Recording 阶段有效)。
  drainSegmentResults();

  switch (phase_) {
    case Phase::Connecting: {
      // 连接中: 只发起一次阻塞连接(wifiTried_ 防重复); 期间屏幕保持静态画面,
      // connectSavedWifiBlocking 内部自喂看门狗, 最坏约 30s。
      if (!wifiTried_) {
        wifiTried_ = true;
        // 作用: wifiRequestActive() —— 取消任何待执行的延迟关闭(保活射频)。
        wifiRequestActive();
        // 作用: connectSavedWifiBlocking(tag, timeoutMs) —— 从 WIFI_STORE 取已存凭据,
        //   扫描确认 AP 在范围后 WiFi.begin + 阻塞轮询至连上或超时(防忙等饿死 IDLE0)。
        const bool ok = connectSavedWifiBlocking("VoiceTx", 20000);
        if (ok) {
          // 作用: WiFi.SSID() 取当前 SSID(Arduino String), 拷入定长缓冲供显示。
          snprintf(ssidBuf_, sizeof(ssidBuf_), "%s", WiFi.SSID().c_str());
          phase_ = Phase::Idle;
        } else {
          phase_ = Phase::WifiFailed;
        }
        requestUpdate();
      }
      break;
    }
    case Phase::WifiFailed: {
      // 失败页: Confirm=Retry(重新发起连接), Back=退出本页。
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        wifiTried_ = false;
        phase_ = Phase::Connecting;
        requestUpdate();
        return;
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        finish();
        return;
      }
      break;
    }
    case Phase::Idle: {
      // 待录页: Confirm=开始录音, Back=退出。
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        if (startRecording()) {
          phase_ = Phase::Recording;
        }
        // 失败时停留 Idle, statusMsg_ 由 render 显示原因。
        requestUpdate();
        return;
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        finish();
        return;
      }
      break;
    }
    case Phase::Recording: {
      // 录音中: 每轮 loop() 采一批(100ms); SD 写失败 → 立即收尾转 Saved。
      if (!recordBatch()) {
        snprintf(statusMsg_, sizeof(statusMsg_), "%s", tr(STR_SD_WRITE_ERR));
        finalizeRecording();
        phase_ = Phase::Saved;
        requestUpdate();
        return;
      }
      // 分段: 每切满 3 秒段触发一次 onSegmentComplete(ASR 上传接入点)。
      segCount_ = samplesWritten_ / kSegSamples;
      if (segCount_ > lastSegCount_) {
        lastSegCount_ = segCount_;
        onSegmentComplete();
      }
      // 转写文本折行缓存: linesDirty_ 时在 loop 侧重算(render 只读), 收到新段文字即更新。
      if (linesDirty_) {
        const auto m = UITheme::getInstance().getMetrics();
        const int w = renderer.getScreenWidth() - m.contentSidePadding * 2;
        lines_ = renderer.wrappedText(UI_12_FONT_ID, transcriptText_.c_str(), w, 128);
        linesDirty_ = false;
      }
      // 计时/段状态按整秒粒度刷屏(墨水屏一次 DU 约 400ms, 每秒一次平衡可读性与刷新量)。
      const int sec = (int)(samplesWritten_ / kSampleRate);
      if (sec != lastProgressSec_) {
        lastProgressSec_ = sec;
        requestUpdate();
      }
      // Left=Retry seg(仅在有失败段时提示): 从 SD 上的完整 WAV 重取失败段再传一次。
      if (failedSegCount_ > 0 &&
          mappedInput.wasReleased(MappedInputManager::Button::Left)) {
        retryFailedSegments();
        requestUpdate();
        return;
      }
      // Confirm=Stop → 收尾转 Saved; Back=退出(先收尾保 WAV 完整, 再离开)。
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        finalizeRecording();
        phase_ = Phase::Saved;
        requestUpdate();
        return;
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        finalizeRecording();
        finish();
        return;
      }
      // 软上限 120s: 到点自动收尾, 防止 SD 被无限写满。
      if (samplesWritten_ >= kMaxSamples) {
        finalizeRecording();
        phase_ = Phase::Saved;
        requestUpdate();
        return;
      }
      break;
    }
    case Phase::Saved: {
      // 确认页: Left=上一项, Right=下一项, Confirm=执行选中项, Back=退出本页。
      if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
        savedSel_ = (savedSel_ + kMenuItems - 1) % kMenuItems;
        requestUpdate();
        return;
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
        savedSel_ = (savedSel_ + 1) % kMenuItems;
        requestUpdate();
        return;
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        if (savedSel_ == 0) {
          // View transcript: 计算分页后转结果页。
          computeTranscriptPages();
          page_ = 0;
          phase_ = Phase::Transcript;
        } else if (savedSel_ == 1) {
          // Re-record: 清转写缓存, 回 Idle 重录(WAV 会在下次 startRecording 被覆盖)。
          transcriptText_.clear();
          lines_.clear();
          linesDirty_ = true;
          phase_ = Phase::Idle;
        } else {
          // Discard: 删除 WAV 后退出本页。
          // 作用: Storage.remove(path) —— 删除单个文件(FAT 删除, 非递归)。
          Storage.remove(kWavPath);
          finish();
          return;
        }
        requestUpdate();
        return;
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        finish();
        return;
      }
      break;
    }
    case Phase::Transcript: {
      // 结果页: Left/Right 翻页, Confirm=Save 存 .txt, Back=回确认页。
      if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
        if (page_ > 0) {
          --page_;
          requestUpdate();
        }
        return;
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
        if (page_ < totalPages_ - 1) {
          ++page_;
          requestUpdate();
        }
        return;
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        saveTranscript();
        return;
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        phase_ = Phase::Saved;
        requestUpdate();
        return;
      }
      break;
    }
  }
}

void VoiceRecorderActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int sidePad = metrics.contentSidePadding;
  const int contentWidth = pageWidth - sidePad * 2;
  const int lineH12 = renderer.getLineHeight(UI_12_FONT_ID);

  // 标题文本: Recording 阶段动态拼计时, Transcript 阶段拼页码, 其余用固定文案。
  char title[64];
  switch (phase_) {
    case Phase::Recording: {
      const unsigned sec = (unsigned)(samplesWritten_ / kSampleRate);
      snprintf(title, sizeof(title), "%s · %02u:%02u", tr(STR_VOICE_RECORDING), sec / 60, sec % 60);
      break;
    }
    case Phase::Saved:
      snprintf(title, sizeof(title), "%s", tr(STR_VOICE_SAVED_TITLE));
      break;
    case Phase::Transcript:
      snprintf(title, sizeof(title), tr(STR_VOICE_TRANSCRIPT_FMT), (unsigned)(page_ + 1),
               (unsigned)totalPages_);
      break;
    default:
      snprintf(title, sizeof(title), "%s", tr(STR_VOICE_TO_TEXT));
      break;
  }
  // 作用: GUI.drawHeader —— 统一标题栏(NOTOSANS_14 粗体居中 + 右上电池 + 底部分隔线)。
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, title);

  int y = metrics.topPadding + metrics.headerHeight + 16;
  const int cx = pageWidth / 2;

  if (phase_ == Phase::Connecting) {
    // ── 连接 Wi-Fi: Wi-Fi 造型 + 状态 + SSID ──
    drawWifiGlyph(cx, y + 130);
    y += 170;
    renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_VOICE_CONNECTING), true, EpdFontFamily::BOLD);
    y += lineH12 + 14;
    if (ssidBuf_[0] != '\0') {
      renderer.drawCenteredText(UI_12_FONT_ID, y, ssidBuf_);
    }
  } else if (phase_ == Phase::WifiFailed) {
    // ── 连接失败: Wi-Fi 造型 + 失败文案 + Retry 提示 ──
    drawWifiGlyph(cx, y + 130);
    y += 170;
    renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_VOICE_WIFI_FAILED), true, EpdFontFamily::BOLD);
    y += lineH12 + 14;
    renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_RETRY));
  } else if (phase_ == Phase::Idle) {
    // ── 待录页: 麦克风造型 + 开始提示(可选错误行) ──
    drawMicIcon(cx, y + 60);
    y += 170;
    renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_VOICE_PRESS_RECORD), true, EpdFontFamily::BOLD);
    y += lineH12 + 14;
    if (statusMsg_[0] != '\0') {
      renderer.drawCenteredText(UI_12_FONT_ID, y, statusMsg_);
    }
  } else if (phase_ == Phase::Recording) {
    // ── 录音中: 状态行(录音点 + 段统计) + 分隔线 + 实时转写滚动文字 ──
    const unsigned kb = (unsigned)((samplesWritten_ * 2) / 1024);
    char segLine[80];
    snprintf(segLine, sizeof(segLine), tr(STR_VOICE_SEG_STATUS), (unsigned)segCount_, kb);
    // 录音点(实心小方块) + 状态行(灰字, 左对齐)。
    renderer.fillRect(sidePad, y + 4, 8, 8, true);
    renderer.drawText(UI_12_FONT_ID, sidePad + 16, y, segLine, false);
    y += lineH12 + 8;
    renderer.drawLine(sidePad, y, pageWidth - sidePad, y, true);
    y += 12;
    // 实时转写区: 只读 lines_ 缓存(折行在 loop 侧重算); 深色=已确认段(ASR 接入前为空区)。
    for (const auto& line : lines_) {
      renderer.drawText(UI_12_FONT_ID, sidePad, y, line.c_str());
      y += lineH12;
      if (y > renderer.getScreenHeight() - metrics.buttonHintsHeight - 8) break;
    }
  } else if (phase_ == Phase::Saved) {
    // ── 录完确认: 信息行 + WAV 路径 + 三项菜单(选中整行反色) ──
    const unsigned totalSec = (unsigned)(samplesWritten_ / kSampleRate);
    const unsigned kb = (unsigned)((samplesWritten_ * 2) / 1024);
    char info[96];
    snprintf(info, sizeof(info), tr(STR_VOICE_INFO_FMT), totalSec, kb, (unsigned)segCount_);
    renderer.drawCenteredText(UI_12_FONT_ID, y, info, true, EpdFontFamily::BOLD);
    y += lineH12 + 10;
    renderer.drawCenteredText(UI_12_FONT_ID, y, kWavPath);
    y += lineH12 + 26;
    const int rowH = 44;
    const char* items[kMenuItems] = {tr(STR_VOICE_VIEW_TRANSCRIPT), tr(STR_VOICE_RERECORD),
                                     tr(STR_VOICE_DISCARD)};
    for (int i = 0; i < kMenuItems; ++i) {
      const bool selected = (i == savedSel_);
      if (selected) {
        // 作用: fillRect(state=true) —— 选中整行黑底, 文字反白(与 SyncApp 选中态一致)。
        renderer.fillRect(sidePad, y, contentWidth, rowH, true);
        renderer.drawText(UI_12_FONT_ID, sidePad + 16, y + (rowH - lineH12) / 2, items[i], false);
      } else {
        renderer.drawText(UI_12_FONT_ID, sidePad + 16, y + (rowH - lineH12) / 2, items[i]);
      }
      y += rowH + 11;
    }
  } else {  // Phase::Transcript
    // ── 结果页: 分页转写文本(空则提示) ──
    if (lines_.empty()) {
      renderer.drawCenteredText(UI_12_FONT_ID, y + 40, tr(STR_VOICE_NO_TRANSCRIPT));
    } else {
      const int start = page_ * linesPerPage_;
      const int end = (int)lines_.size() < start + linesPerPage_ ? (int)lines_.size()
                                                                 : start + linesPerPage_;
      for (int i = start; i < end; ++i) {
        renderer.drawText(UI_12_FONT_ID, sidePad, y, lines_[i].c_str());
        y += lineH12;
      }
    }
  }

  // ── 底部按键提示(按阶段映射; 空串槽位不绘制, 与 drawButtonHints 行为一致) ──
  const char* back = tr(STR_BACK);
  const char* none = "";
  const char* b1 = none;
  const char* b2 = none;
  const char* b3 = none;
  const char* b4 = none;
  switch (phase_) {
    case Phase::WifiFailed:
      b1 = back;
      b2 = tr(STR_RETRY);
      break;
    case Phase::Idle:
      b1 = back;
      b2 = tr(STR_VOICE_RECORD);
      break;
    case Phase::Recording:
      b1 = back;
      b2 = tr(STR_VOICE_STOP);
      // Retry seg 仅在有失败段时出现(ASR 接入后生效)。
      if (failedSegCount_ > 0) b3 = tr(STR_VOICE_RETRY_SEG);
      break;
    case Phase::Saved:
      b1 = back;
      b2 = tr(STR_VOICE_OK);
      b3 = tr(STR_VOICE_UP);
      b4 = tr(STR_VOICE_DOWN);
      break;
    case Phase::Transcript:
      b1 = back;
      b2 = tr(STR_VOICE_SAVE);
      b3 = tr(STR_VOICE_PREV);
      b4 = tr(STR_VOICE_NEXT);
      break;
    case Phase::Connecting:
    default:
      break;  // 连接中为阻塞忙等, 按键提示不画(画了也不响应, 不误导用户)。
  }
  // 作用: mapLabels(back, confirm, previous, next) —— 按物理按键位序重排四个语义标签。
  const auto labels = mappedInput.mapLabels(b1, b2, b3, b4);
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  // 作用: displayBuffer() 把帧缓冲推上屏 —— 墨水屏"画完必须显式推屏"模型。
  renderer.displayBuffer();
}
