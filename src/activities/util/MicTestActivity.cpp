#include "MicTestActivity.h"

// ===========================================================================
// MicTestActivity.cpp —— 麦克风测试页实现(模拟麦 GPIO1=ADC1_CH0, 16kHz/5s → SD WAV)
// ---------------------------------------------------------------------------
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   "MicTestActivity.h"      → 本类声明(见该文件头注释)。
//   <Arduino.h>(经 GfxRenderer.h 间接) → analogRead(读 ADC 原始码值)/micros()(微秒节拍)。
//   <BoardConfig.h>          → BoardConfig::isE39P1()(判定当前板型是否带 GPIO1 模拟麦)。
//   <GfxRenderer.h>          → GfxRenderer 渲染器(clearScreen/drawText/drawCenteredText/
//                              fillRect/drawRect/wrappedText/getLineHeight/displayBuffer/
//                              getScreenWidth/getScreenHeight)。
//   <I18n.h>                 → tr()(按当前语言取文案; 本页标题/按钮标签复用既有 STRID)。
//   "components/UITheme.h"   → UITheme::getInstance().getMetrics()(topPadding/headerHeight/
//                              contentSidePadding/verticalSpacing 版面度量)与 GUI 全局对象
//                              (drawHeader/drawButtonHints)。
//   "fontIds.h"              → UI_12_FONT_ID / UI_12_FONT_ID / UI_12_FONT_ID 字体 ID。
//   "util/TaskWatchdog.h"    → resetTaskWatchdogIfSubscribed()(采样批次内喂 TWDT)。
// ===========================================================================

#include <Arduino.h>  // analogRead(读 ADC 码值) / micros(采样节拍) / snprintf 所需的底层声明
#include <BoardConfig.h>
#include <GfxRenderer.h>
#include <I18n.h>

#include "components/UITheme.h"
#include "fontIds.h"
#include "I18nKeys.h"
#include "util/TaskWatchdog.h"

const char* const TAG = "MicTest";

// ---- 采样参数(与 e39p1 参考工程 mic_test.cpp 一致) ----
// 模拟麦引脚: e39p1 原理图 IO1_MIC_ADC → ESP32-S3 GPIO1 → ADC1_CH0。
// 注意: GPIO1 属 ADC1(不是被 Wi-Fi 占用的 ADC2), 采样不受 Wi-Fi/BLE 开关影响。
static constexpr int kMicAdcPin = 1;
static constexpr uint32_t kSampleRate = 16000;     // 16kHz 语音采样率
static constexpr uint32_t kDurationSec = 5;        // 录 5 秒
static constexpr uint32_t kStartDelayMs = 3000;    // 打开界面后等待 3 秒再开始录音
static constexpr uint32_t kTotalSamples = kSampleRate * kDurationSec;  // 80000
// 每批 100ms = 1600 样本; 5 秒共 50 批(与参考工程"分批避开看门狗"同构)。
static constexpr int kBatchSamples = (int)(kSampleRate / 10);
// 每样本节拍周期: 1s/16k = 62.5us。自旋等节拍保证时间轴均匀。
static constexpr uint32_t kSampleIntervalUs = 1000000UL / kSampleRate;
// WAV 落盘路径: SD 根目录(本工程 SD 挂在 VFS 根, 如 /.crosspoint/sleep_frame.bin 同级)。
static constexpr char kWavPath[] = "/mic_test.wav";

// 【作用】把 44 字节标准 WAV 头写入文件(HALFILE 版; 参考 mic_test.cpp 的 fwrite 写法)。
//         直接按小端内存序写多字节字段(Xtensa 即小端, 与参考工程一致)。
// 【入参】f         —— 目标文件(已打开、可写);
//         dataBytes —— PCM 数据字节数(采样前传 0 占位, 录完回填真实值)。
// 【返回值】无。
static void writeWavHeader(HalFile& f, uint32_t dataBytes) {
  const uint32_t riffSize = 36 + dataBytes;       // RIFF 块总长(不含自身 8B 头)
  const uint32_t fmtSize = 16;                    // fmt 子块固定 16B
  const uint16_t audioFmt = 1;                    // 1 = PCM(无压缩)
  const uint16_t numCh = 1;                       // 单声道
  const uint32_t sampleRate = kSampleRate;        // 16000
  const uint32_t byteRate = kSampleRate * 2;      // 16-bit × 单声道 → 32000 B/s
  const uint16_t blockAlign = 2;                  // 每样本块 2 字节
  const uint16_t bits = 16;                       // 量化位深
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

void MicTestActivity::onEnter() {
  Activity::onEnter();
  // 复位状态: 每次进入都从"倒计时"页起(打开后等 3s 自动录音, 支持反复进出重测)。
  phase_ = Phase::Countdown;
  countdownStartMs_ = millis();
  lastCountdownSec_ = -1;
  samplesWritten_ = 0;
  rawMin_ = 4095;
  rawMax_ = 0;
  rawSum_ = 0;
  lastProgressSec_ = -1;
  saved_ = false;
  statusLine_[0] = '\0';
  requestUpdate();
}

void MicTestActivity::onExit() {
  // 作用: 兜底关闭可能仍打开的 WAV 句柄 —— 正常流程在 finalizeRecording() 里关,
  //       这里只防"录音中异常退出"(理论上按钮在录音中被忽略, 到不了这里, 但求稳防句柄泄漏)。
  if (wavFile_.isOpen()) {
    wavFile_.close();
  }
  Activity::onExit();
}

// 【作用】开始录音: 前置检查(SD 就绪 + 板型)→ 打开 WAV → 占位头 → 置 Recording。
// 【返回值】true=已开始; false=失败(原因已写入 statusLine_, 页面转 Done 显示)。
bool MicTestActivity::startRecording() {
  // 作用: BoardConfig::isE39P1() 判定当前板型 —— GPIO1 模拟麦是 e39p1 专属接线,
  //       其它板型上 GPIO1 未必是麦, 盲测会得出误导性结论。
  if (!BoardConfig::isE39P1()) {
    snprintf(statusLine_, sizeof(statusLine_), tr(STR_UNSUPPORTED_BOARD));
    return false;
  }
  // 作用: Storage.ready() 复用 setup 阶段已挂载的全局 Storage(HalStorage),
  //       不重新挂载; 未插卡时 WAV 无处可写, 直接报错。
  if (!Storage.ready()) {
    snprintf(statusLine_, sizeof(statusLine_), tr(STR_SD_NOT_READY));
    return false;
  }
  // 作用: openFileForWrite(moduleName, path, file) 以截断方式建/覆盖 /mic_test.wav,
  //       返回 false=打开失败(卡满/写保护)。
  if (!Storage.openFileForWrite(TAG, kWavPath, wavFile_)) {
    snprintf(statusLine_, sizeof(statusLine_), tr(STR_MIC_CANNOT_CREATE), kWavPath);
    return false;
  }
  // 作用: 先写 data 长度为 0 的占位头占住文件前 44 字节, 采样流式追加在其后;
  //       真实长度录完由 finalizeRecording() seekSet(0) 回填(流式 WAV 标准做法)。
  writeWavHeader(wavFile_, 0);
  samplesWritten_ = 0;
  rawMin_ = 4095;
  rawMax_ = 0;
  rawSum_ = 0;
  lastProgressSec_ = -1;
  LOG_INF(TAG, "recording %us @ %uHz to %s ...", (unsigned)kDurationSec, (unsigned)kSampleRate, kWavPath);
  return true;
}

// 【作用】采一批样本(≤100ms): 自旋节拍到 62.5us/样本, analogRead 原始码,
//         统计 min/max/sum, 转居中 16-bit PCM 后立即写盘。
// 【返回值】true=本批成功; false=SD 写失败(应中止录音)。
bool MicTestActivity::recordBatch() {
  // 作用: 喂任务看门狗 —— 采样批次是 loopTask 上的忙等循环(最长 100ms),
  //       虽远短于 TWDT 5s, 但按项目铁律"阻塞操作喂看门狗"逐批显式续期, 防御性编程。
  resetTaskWatchdogIfSubscribed();

  const uint32_t remain = kTotalSamples - samplesWritten_;
  const int n = (remain < (uint32_t)kBatchSamples) ? (int)remain : kBatchSamples;
  // 自旋节拍采样: 以批次起点为基准, 每样本目标时刻递增 62.5us, 落后则空转等待。
  // (与参考工程"deadline 批内循环"不同点: 这里主动配速保证采样率贴近 16kHz,
  //  参考工程只按能力尽量采; WAV 头按 16kHz 声明, 配速让回放速度正确。)
  uint32_t nextUs = micros();
  for (int i = 0; i < n; ++i) {
    while ((int32_t)(micros() - nextUs) < 0) {
      // 空转等节拍(单次最长 62.5us, 不喂狗不碍事)
    }
    nextUs += kSampleIntervalUs;
    // 作用: analogRead(GPIO1) 读 ADC1_CH0 原始 12-bit 码值(0~4095)。
    //       Arduino 默认 12bit 分辨率 + 11dB 衰减(满量程约 3.1V), 与参考工程
    //       ADC_ATTEN_DB_12 的量程基本相当, 麦偏置约在半量程附近。
    const int raw = analogRead(kMicAdcPin);
    if (raw < rawMin_) rawMin_ = raw;
    if (raw > rawMax_) rawMax_ = raw;
    rawSum_ += raw;
    // 12→16bit: 减去中点 2048 去直流偏置, 左移 3 位放大到 16-bit 满摆幅(与参考工程一致)。
    batchBuf_[i] = (int16_t)((raw - 2048) << 3);
  }
  // 立即落盘: 本批 n 样本 × 2B。写失败(卡拔出/满)即返回 false 让上层收尾。
  const size_t bytes = (size_t)n * 2;
  if (wavFile_.write(batchBuf_, bytes) != bytes) {
    return false;
  }
  samplesWritten_ += n;
  return true;
}

// 【作用】收尾: 回填 WAV 头真实长度、关文件、汇总统计打日志。
void MicTestActivity::finalizeRecording() {
  const uint32_t dataBytes = samplesWritten_ * 2;
  // 作用: seekSet(0) 回到文件头, 重写 44B 头把占位的 dataBytes=0 换成真实值;
  //       SdFat 随机写支持该回填(流式录音器的标准做法)。
  if (wavFile_.isOpen()) {
    if (wavFile_.seekSet(0)) {
      writeWavHeader(wavFile_, dataBytes);
    }
    wavFile_.close();
  }
  saved_ = (samplesWritten_ > 0);
  const int avg = (samplesWritten_ > 0) ? (int)(rawSum_ / samplesWritten_) : 0;
  const int swing = rawMax_ - rawMin_;
  // 作用: LOG_INF 输出与参考工程同格式的统计行(min/max/avg/swing), 产测可直接看串口判读。
  LOG_INF(TAG, "min=%d max=%d avg=%d swing=%d", rawMin_, rawMax_, avg, swing);
  LOG_INF(TAG, "WAV saved: %s (%u bytes)", kWavPath, (unsigned)(44 + dataBytes));
  snprintf(statusLine_, sizeof(statusLine_), "min=%d max=%d avg=%d swing=%d",
           rawMin_, rawMax_, avg, swing);
}

void MicTestActivity::loop() {
  switch (phase_) {
    case Phase::Countdown: {
      // 倒计时 3 秒: 不等待按键, 到点自动开始录音(方便产测一键出声即录)。
      // 倒计时结束前允许 Back 中途退出本页。
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        finish();
        return;
      }
      if (millis() - countdownStartMs_ >= kStartDelayMs) {
        // 作用: 3 秒已到 → 启动录音; startRecording() 内部做板型/SD 前置检查。
        if (startRecording()) {
          phase_ = Phase::Recording;
        } else {
          phase_ = Phase::Done;  // 前置检查失败: 转完成页显示失败原因
        }
        requestUpdate();
        return;
      }
      // 倒计时显示按整秒粒度刷屏(墨水屏一次刷新 ~400ms, 每秒一次共 3 次)。
      const uint32_t elapsed = millis() - countdownStartMs_;
      const uint32_t remain = (elapsed >= kStartDelayMs) ? 0 : (kStartDelayMs - elapsed);
      const int sec = (int)((remain + 999) / 1000);  // 向上取整: 3/2/1 倒数
      if (sec != lastCountdownSec_) {
        lastCountdownSec_ = sec;
        requestUpdate();
      }
      break;
    }
    case Phase::Recording: {
      // 采样中: 每轮 loop() 采一批(100ms); SD 写失败 → 立即收尾转 Done。
      if (!recordBatch()) {
        snprintf(statusLine_, sizeof(statusLine_), tr(STR_SD_WRITE_ERR));
        finalizeRecording();
        saved_ = false;
        phase_ = Phase::Done;
        requestUpdate();
        return;
      }
      // 进度按整秒粒度刷屏: 墨水屏一次 DU 刷新 ~400ms, 每秒一次共 5 次, 平衡可读性与刷新量。
      const int sec = (int)(samplesWritten_ / kSampleRate);
      if (sec != lastProgressSec_) {
        lastProgressSec_ = sec;
        requestUpdate();
      }
      // 采满 5 秒: 收尾(回填头+关文件+统计)转 Done。
      if (samplesWritten_ >= kTotalSamples) {
        finalizeRecording();
        phase_ = Phase::Done;
        requestUpdate();
      }
      break;
    }
    case Phase::Done: {
      // 完成页: 任意返回/确认/触摸 → 退出本页回上一界面。
      int x = 0, y = 0;
      if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
          mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
          mappedInput.wasScreenTapped(x, y)) {
        finish();
        return;
      }
      break;
    }
  }
}

void MicTestActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int contentWidth = pageWidth - metrics.contentSidePadding * 2;
  const int x = metrics.contentSidePadding;

  // 标题栏(复用统一版式; 测试页无 STRID, 标题直接用英文字面量, 符合"UI 文案一律英文")。
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                 tr(STR_MICROPHONE_TEST));

  int y = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing * 2;
  const int lineH10 = renderer.getLineHeight(UI_12_FONT_ID);
  const int lineH12 = renderer.getLineHeight(UI_12_FONT_ID);

  if (phase_ == Phase::Countdown) {
    // ── 倒计时页: 提示即将开始, 显示 3 秒倒数 ──
    renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_GET_READY), true, EpdFontFamily::BOLD);
    y += lineH12 + metrics.verticalSpacing * 3;

    const uint32_t elapsed = millis() - countdownStartMs_;
    const uint32_t e = (elapsed > kStartDelayMs) ? kStartDelayMs : elapsed;  // 限幅防越界
    const uint32_t remain = kStartDelayMs - e;
    char cd[48];
    snprintf(cd, sizeof(cd), tr(STR_RECORDING_STARTS_IN), (unsigned)((remain + 999) / 1000));
    renderer.drawCenteredText(UI_12_FONT_ID, y, cd);
    y += lineH10 + metrics.verticalSpacing * 2;

    // 倒计时进度条: 黑色外框 + 按已等待比例填充的黑色内条(e-ink 双色)。
    const int barW = contentWidth;
    const int barH = 28;
    const int innerW = barW - 8;
    const int fillW = (int)((uint64_t)innerW * e / kStartDelayMs);
    renderer.drawRect(x, y, barW, barH, 2, true);
    if (fillW > 0) {
      renderer.fillRect(x + 4, y + 4, fillW, barH - 8, true);
    }
  } else if (phase_ == Phase::Recording) {
    // ── 录音中: 状态 + 进度条 ──
    renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_RECORDING), true, EpdFontFamily::BOLD);
    y += lineH12 + metrics.verticalSpacing * 3;

    char progress[48];
    snprintf(progress, sizeof(progress), "%us / %us", (unsigned)(samplesWritten_ / kSampleRate),
             (unsigned)kDurationSec);
    renderer.drawCenteredText(UI_12_FONT_ID, y, progress);
    y += lineH10 + metrics.verticalSpacing * 2;

    // 进度条: 黑色外框 + 按采样比例填充的黑色内条(e-ink 双色, fillRect state=true 为黑)。
    const int barW = contentWidth;
    const int barH = 28;
    const int innerW = barW - 8;
    const int fillW =
        (int)((uint64_t)innerW * samplesWritten_ / kTotalSamples);  // 64 位中间量防溢出
    renderer.drawRect(x, y, barW, barH, 2, true);
    if (fillW > 0) {
      renderer.fillRect(x + 4, y + 4, fillW, barH - 8, true);
    }
  } else {
    // ── 完成页: 统计结果(或失败原因) + 落盘信息 ──
    renderer.drawCenteredText(UI_12_FONT_ID, y, saved_ ? tr(STR_TEST_FINISHED) : tr(STR_TEST_FAILED), true,
                              EpdFontFamily::BOLD);
    y += lineH12 + metrics.verticalSpacing * 2;

    if (statusLine_[0] != '\0') {
      renderer.drawCenteredText(UI_12_FONT_ID, y, statusLine_);
      y += lineH10 + metrics.verticalSpacing;
    }
    if (saved_) {
      char fileInfo[64];
      snprintf(fileInfo, sizeof(fileInfo), "%s (%u bytes)", kWavPath,
               (unsigned)(44 + samplesWritten_ * 2));
      renderer.drawCenteredText(UI_12_FONT_ID, y, fileInfo);
      y += lineH10 + metrics.verticalSpacing;
      renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_PLAYBACK_HINT));
    }
    y += metrics.verticalSpacing;
    renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_PRESS_BACK_EXIT));
  }

  // 底部按键提示: Countdown/Done 给 Back(可中途退出), Recording 中不给(按键已被忽略)。
  if (phase_ != Phase::Recording) {
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }

  // 作用: displayBuffer() 把帧缓冲推上 SSD1680 —— 墨水屏是"画完必须显式推屏"模型。
  renderer.displayBuffer();
}
