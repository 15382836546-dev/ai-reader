#include <HalDisplay.h>
#include <HalGPIO.h>

// Global HalDisplay instance
HalDisplay display;

#define SD_SPI_MISO 7

HalDisplay::HalDisplay() : einkDisplay(EPD_SCLK, EPD_MOSI, EPD_CS, EPD_DC, EPD_RST, EPD_BUSY) {}

HalDisplay::~HalDisplay() {}

void HalDisplay::begin(bool seamless) {
  // Set X3-specific panel mode before initializing.
  if (gpio.deviceIsX3()) {
    einkDisplay.setDisplayX3();
  }

  einkDisplay.begin();

  if (seamless) {
    // Defuse the SDK's X3 _x3InitialFullSyncsRemaining counter (no-op on X4)
    // so the first paint isn't promoted to FULL (~770ms). Skips the wakeup-
    // gated requestResync() below for the same reason.
    einkDisplay.skipInitialResync();
    return;
  }
  // Request resync after specific wakeup events to ensure clean display state.
  const auto wakeupReason = gpio.getWakeupReason();
  if (wakeupReason == HalGPIO::WakeupReason::PowerButton || wakeupReason == HalGPIO::WakeupReason::AfterFlash ||
      wakeupReason == HalGPIO::WakeupReason::Other) {
    einkDisplay.requestResync();
  }
}

void HalDisplay::clearScreen(uint8_t color) const { einkDisplay.clearScreen(color); }

void HalDisplay::drawImage(const uint8_t* imageData, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                           bool fromProgmem) const {
  einkDisplay.drawImage(imageData, x, y, w, h, fromProgmem);
}

void HalDisplay::drawImageTransparent(const uint8_t* imageData, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                                      bool fromProgmem) const {
  einkDisplay.drawImageTransparent(imageData, x, y, w, h, fromProgmem);
}

EInkDisplay::RefreshMode convertRefreshMode(HalDisplay::RefreshMode mode) {
  switch (mode) {
    case HalDisplay::FULL_REFRESH:
      return EInkDisplay::FULL_REFRESH;
    case HalDisplay::HALF_REFRESH:
      return EInkDisplay::HALF_REFRESH;
    case HalDisplay::FAST_REFRESH:
    default:
      return EInkDisplay::FAST_REFRESH;
  }
}

void HalDisplay::displayBuffer(HalDisplay::RefreshMode mode, bool turnOffScreen) {
  if (gpio.deviceIsX3() && mode == RefreshMode::HALF_REFRESH) {
    einkDisplay.requestResync(1);
  }

  einkDisplay.displayBuffer(convertRefreshMode(mode), turnOffScreen);
}

void HalDisplay::forceFullClearNext() {
  // [e39p1 强制全清 2026-08-05] 透传到 FreeInkDisplay（e39p1 单缓冲：清 _prevFb + 强制 GC）。
  einkDisplay.forceFullClearNext();
}

void HalDisplay::forceSoftClearNext() {
  // [2026-10-22 白刷] 透传到 FreeInkDisplay::forceSoftClearNext()（清 _prevFb + 强制全清，
  //   白侧波形面板上过程整屏白闪不黑闪；不支持的面板自动退化 GC 黑闪）。
  //   [2026-10-22 白刷回滚] UC8279 白刷表实测驱黑已删, 驱动侧 soft 预约现回落 LUT_GC 黑闪。
  einkDisplay.forceSoftClearNext();
}

void HalDisplay::forceDeepClearNext() {
  // [2026-11-06 深度清屏] 透传到 FreeInkDisplay::forceDeepClearNext()（清 _prevFb + 强制全清,
  //   e39p1 波形走 LUT_GC_DEEP: WW 白恢复 24→56 帧, ~1292ms; 不支持的面板退化普通 GC 黑闪）。
  einkDisplay.forceDeepClearNext();
}

void HalDisplay::forceDoubleClearNext() {
  // [2026-11-06 双遍清屏] 透传到 FreeInkDisplay::forceDoubleClearNext()(清 _prevFb + 强制全清,
  //   e39p1 拆两遍: 白刷 LUT_SOFT → 0x02 断电静置 200ms → 黑刷 LUT_GC_DEEP, 总 ~2s;
  //   不支持的面板退化普通 GC 黑闪)。
  einkDisplay.forceDoubleClearNext();
}

void HalDisplay::runLutExperimentSuite() {
  // [2026-10-22 LUTEXP] 透传到 FreeInkDisplay::runLutExperimentSuite()(仅 e39p1/UC8279 生效)。
  einkDisplay.runLutExperimentSuite();
}

void HalDisplay::clearToBlack() {
  // [e39p1 切换纯黑屏 2026-08-06] 透传到 FreeInkDisplay（e39p1 单缓冲：下一帧先显示纯黑屏）。
  einkDisplay.clearToBlack();
}

void HalDisplay::releasePrevFrameBuffer() {
  // [e39p1 低内存救急 2026-08-31] 透传：释放差分基准帧缓冲 _prevFb，回收 51.75KB 内部 DRAM。
  //   仅 e39p1 单缓冲构建有 _prevFb；其它构建为空操作。详见 FreeInkDisplay.h 同名方法注释。
  einkDisplay.releasePrevFrameBuffer();
}

bool HalDisplay::ensurePrevFrameBuffer() {
  // [e39p1 低内存救急 2026-08-31] 透传：重建被释放的 _prevFb（幂等）。
  //   返回 false 表示内存仍不足、分配失败，调用方应放弃本帧刷新。
  return einkDisplay.ensurePrevFrameBuffer();
}

void HalDisplay::releaseBuffers() {
  // [2026-10-31 修复③] 透传：释放活动帧缓冲 frameBuffer0 + 异步影子缓冲（单缓冲 e39p1 即 52KB），
  //   与已释放的 _prevFb 空洞合并为 ~104KB 连续块，给退出时阻塞 TLS 上报腾堆。详见 FreeInkDisplay::releaseBuffers()。
  einkDisplay.releaseBuffers();
}

bool HalDisplay::lendPrevFrameBufferStorage() {
  // [e39p1 EPUB 图片解压适配 2026-09-22] 透传：把 _prevFb 借出给 buildscratch(保持分配不 free),
  //   供流式解压零堆占用地拿 ~43KB state+window; 仅 e39p1 单缓冲构建有效, 详见 FreeInkDisplay.h。
  return einkDisplay.lendPrevFrameBufferStorage();
}

void HalDisplay::returnPrevFrameBufferStorage() {
  // [e39p1 EPUB 图片解压适配 2026-09-22] 透传：注销 _prevFb 借出(不 free)。
  einkDisplay.returnPrevFrameBufferStorage();
}

void HalDisplay::setBaselessMode(bool enabled) {
  // [e39p1 baseless 全刷模式 2026-09-15] 透传：进入/退出"无基准全刷"模式
  //   (释放 52KB _prevFb + 后续所有刷新走 baseless FULL_REFRESH)。详见 FreeInkDisplay::setBaselessMode。
  einkDisplay.setBaselessMode(enabled);
}

void HalDisplay::setWhiteFlashPeriod(int period) {
  // [e39p1 白刷周期 2026-11-02] 透传：设置 baseless 白刷周期。详见 FreeInkDisplay::setWhiteFlashPeriod。
  einkDisplay.setWhiteFlashPeriod(period);
}

void HalDisplay::setBlackBaseMode(bool enabled) {
  // [2026-11-07 黑基准差分] 透传：进入/退出"纯黑即默认页"黑基准差分模式。
  //   语义/建立帧/清屏预约消费/退出顺序详见 FreeInkDisplay::setBlackBaseMode。
  einkDisplay.setBlackBaseMode(enabled);
}

bool HalDisplay::isBlackBaseMode() const {
  // [2026-11-07 黑基准差分] 透传：查询当前是否处于黑基准差分模式。
  return einkDisplay.isBlackBaseMode();
}

void HalDisplay::setInverted(bool inverted) {
  // [2026-11-07 全局深色模式] 透传：全局黑底白字总开关。置 true 后每次推屏在 facade 层
  //   整帧取反(帧缓冲保持逻辑色, 绘制代码零改动); 首次推屏自动 FAST→HALF 提升保证差分
  //   极性一致。详见 FreeInkDisplay::setInverted。
  einkDisplay.setInverted(inverted);
}

bool HalDisplay::isInverted() const {
  // [2026-11-07 全局深色模式] 透传：查询当前全局反色状态。
  return einkDisplay.isInverted();
}

bool HalDisplay::isBaselessMode() const {
  // [e39p1 baseless 全刷模式 2026-09-15] 透传：查询当前是否处于无基准全刷模式。
  return einkDisplay.isBaselessMode();
}

void HalDisplay::displayWindow(uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool turnOffScreen) {
  // [e39p1 去重影 2026-08-03] 透传到 EInkDisplay::displayWindow，坐标=帧缓冲像素。
  einkDisplay.displayWindow(x, y, w, h, turnOffScreen);
}

void HalDisplay::displayBufferAsync(HalDisplay::RefreshMode mode) {
  if (gpio.deviceIsX3() && mode == RefreshMode::HALF_REFRESH) {
    einkDisplay.requestResync(1);
  }

  einkDisplay.displayBufferAsyncNoShadow(convertRefreshMode(mode));
}

void HalDisplay::waitRefreshComplete() { einkDisplay.waitRefreshComplete(); }

bool HalDisplay::supportsAsyncRefresh() const { return einkDisplay.supportsAsyncRefresh(); }

void HalDisplay::refreshDisplay(HalDisplay::RefreshMode mode, bool turnOffScreen) {
  if (gpio.deviceIsX3() && mode == RefreshMode::HALF_REFRESH) {
    einkDisplay.requestResync(1);
  }

  einkDisplay.refreshDisplay(convertRefreshMode(mode), turnOffScreen);
}

void HalDisplay::setBusyWaitSliceHook(bool (*sliceHook)(int8_t busyPin, uint8_t busyLevel)) {
  // 透传到 FreeInkDisplay(EpdBus): 其 busyIdle() 在 BUSY 等待超过 BUSY_WAIT_HOOK_THRESHOLD_MS(20ms)
  // 后每步调用本钩子, 钩子内 resetTaskWatchdogIfSubscribed() 喂狗即可化解"刷新阻塞 >5s TWDT"整类问题。
  // 零改 SDK: 仅转发函数指针, EpdBus 持有并触发。
  einkDisplay.setBusyWaitSliceHook(sliceHook);
}

void HalDisplay::deepSleep() { einkDisplay.deepSleep(); }

uint8_t* HalDisplay::getFrameBuffer() const { return einkDisplay.getFrameBuffer(); }
uint8_t* HalDisplay::getPrevFrameBuffer() const { return einkDisplay.getPrevFrameBuffer(); }

uint8_t* HalDisplay::lendFrameBufferStorage(uint32_t* sizeOut) { return einkDisplay.lendBuildStorage(sizeOut); }

void HalDisplay::returnFrameBufferStorage() { einkDisplay.returnBuildStorage(); }

void HalDisplay::copyGrayscaleBuffers(const uint8_t* lsbBuffer, const uint8_t* msbBuffer) {
  einkDisplay.copyGrayscaleBuffers(lsbBuffer, msbBuffer);
}

void HalDisplay::displayGrayscaleBase(RefreshMode fallback, bool turnOffScreen) {
  // X3: a HALF fallback means the caller wants a clean base (e.g. the sleep
  // cover, a full-screen swap from arbitrary prior content). Without this, the
  // X3 grayscale base takes its gentle differential happy path and the prior
  // home/reader frame ghosts through the soft aa_pre_bw_mid waveform. Forcing a
  // resync makes displayGrayscaleBase clear first, matching displayBuffer(HALF).
  // The reader's FAST path is deliberately left on the differential path so
  // per-page grayscale stays cheap.
  if (gpio.deviceIsX3() && fallback == RefreshMode::HALF_REFRESH) {
    einkDisplay.requestResync(1);
  }

  einkDisplay.displayGrayscaleBase(convertRefreshMode(fallback), turnOffScreen);
}

void HalDisplay::preconditionGrayscale() { einkDisplay.preconditionGrayscale(); }

void HalDisplay::preconditionGrayscale(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
  einkDisplay.preconditionGrayscale(x, y, w, h);
}

void HalDisplay::copyGrayscaleLsbBuffers(const uint8_t* lsbBuffer) { einkDisplay.copyGrayscaleLsbBuffers(lsbBuffer); }

void HalDisplay::copyGrayscaleMsbBuffers(const uint8_t* msbBuffer) { einkDisplay.copyGrayscaleMsbBuffers(msbBuffer); }

void HalDisplay::cleanupGrayscaleBuffers(const uint8_t* bwBuffer) { einkDisplay.cleanupGrayscaleBuffers(bwBuffer); }

void HalDisplay::displayGrayBuffer(bool turnOffScreen) { einkDisplay.displayGrayBuffer(turnOffScreen); }

void HalDisplay::writeGrayscalePlaneStrip(bool lsbPlane, const uint8_t* rows, uint16_t yStart, uint16_t numRows) {
  einkDisplay.writeGrayscalePlaneStrip(lsbPlane ? EInkDisplay::GRAY_PLANE_LSB : EInkDisplay::GRAY_PLANE_MSB, rows,
                                       yStart, numRows);
}

bool HalDisplay::supportsStripGrayscale() const { return einkDisplay.supportsStripGrayscale(); }
bool HalDisplay::supportsGrayscale() const { return einkDisplay.supportsGrayscale(); }

uint16_t HalDisplay::getDisplayWidth() const { return einkDisplay.getDisplayWidth(); }

uint16_t HalDisplay::getDisplayHeight() const { return einkDisplay.getDisplayHeight(); }

uint16_t HalDisplay::getDisplayWidthBytes() const { return einkDisplay.getDisplayWidthBytes(); }

uint32_t HalDisplay::getBufferSize() const { return einkDisplay.getBufferSize(); }
