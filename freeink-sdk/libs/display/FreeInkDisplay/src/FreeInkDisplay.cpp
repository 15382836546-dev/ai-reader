#include "FreeInkDisplay.h"

#include <BoardConfig.h>

#include <cstring>
#include <cstdlib>  // malloc/free (used by clearToBlack 纯黑屏暂存缓冲，所有构建均需)
#ifndef ARDUINO
#include <fstream>
#include <vector>
#endif
#if FREEINK_FB_PSRAM
#include "esp_heap_caps.h"
#endif

#include "driver/PanelDriver.h"

#include <BuildScratch.h>

// Which panel drivers link is derived from the device set (-DFREEINK_DEVICE_*)
// in BoardConfig.h, included above, which defines each FREEINK_DRIVER_* to 0/1.
// A build links the drivers it can reach and selects among them at runtime
// (X3 + X4 both link in the generic C3 build; setDisplayX3() picks at runtime).

#if FREEINK_DRIVER_SSD1677
#include "driver/Ssd1677Driver.h"
#endif
#if FREEINK_DRIVER_UC8253_X3
#include "driver/Uc8253X3Driver.h"
#endif
#if FREEINK_DRIVER_UC8279
#include "driver/Uc8279Driver.h"
#endif
#if FREEINK_DRIVER_ED2208
#include "driver/Ed2208M5Driver.h"
#endif

// [e39p1 白刷周期黑闪 2026-10-31 / 2026-11-02 / 2026-11-06 全量白→黑] 无基准(baseless)降级分支的
//   "白刷周期": 每 _whiteFlashPeriod 次白刷(LUT_SOFT 整屏白闪 ~600ms)后第 +1 次改黑刷(LUT_GC ~880ms)。
//   历史演化: 8 → 4(2026-11-03) → 0(2026-11-06)。0 = 每帧都黑刷(++count > 0 恒真, 禁白刷) ——
//   用户指令"所有触发白刷的操作都改成黑刷"后, PhonePush/CloudBookDownload/VRCode(扫码绑定/重新配网)/
//   SystemUpdate(升级)等 baseless 界面统一每帧黑闪, 不再出现周期白闪。
//   例外: EPUB 阅读器 onEnter 显式 setWhiteFlashPeriod(7) 保留阅读期白刷(差分快刷过渡形态, 用户拍板);
//         手机/电脑/热点传书页已各自显式 setWhiteFlashPeriod(0), 与本默认一致(幂等)。
//   仅影响 baseless 降级分支(无 _prevFb 时); 正常差分快刷(DU)不走本计数。
static constexpr int kWhiteFlashPeriodDefault = 0;
#if FREEINK_DRIVER_M5_OFFICIAL
#include "driver/M5OfficialDriver.h"
#endif
#if FREEINK_DRIVER_UC8253_MURPHY
#include "driver/Uc8253MurphyDriver.h"
#endif
#if FREEINK_DRIVER_LGFX_EPD
#include "driver/LgfxEpdDriver.h"
#endif
#if FREEINK_DRIVER_IT8951
#include "driver/It8951Driver.h"
#endif
#if FREEINK_DRIVER_SSD1680
#include "driver/UC8279Driver.h"
#endif
#if FREEINK_DRIVER_SSD1680_42
#include "driver/SSD1680_42Driver.h"
#endif

namespace freeink {
namespace {
RefreshMode toInternal(FreeInkDisplay::RefreshMode m) {
  switch (m) {
    case FreeInkDisplay::FULL_REFRESH: return RefreshMode::Full;
    case FreeInkDisplay::HALF_REFRESH: return RefreshMode::Half;
    default: return RefreshMode::Fast;
  }
}

void invertBytes(uint8_t* buffer, const uint32_t size) {
  if (!buffer) return;
  for (uint32_t i = 0; i < size; ++i) {
    buffer[i] = static_cast<uint8_t>(~buffer[i]);
  }
}

// [2026-11-07 黑基准差分] "old RAM 写全黑"哨兵地址: displayBuffer 黑基分支的建立帧把它作为
//   prev 传给驱动, UC8279Driver::display 识别该值后把控制器 old RAM(0x10) 写成全黑常量流
//   (绝不解引用该指针)。与 Uc8279Driver.h 的 kBlackOldRamSentinel() 同值 —— 在此本地重复定义
//   是为了不无条件 include Uc8279Driver.h(该头仅在 FREEINK_DRIVER_UC8279 构建编入, X3 等
//   其它设备构建下黑基分支代码也要能编译; 运行时由 isE39P1Family() 守卫不会走到驱动)。
const uint8_t* const kBlackOldRam = reinterpret_cast<const uint8_t*>(1);

// ============================================================================
// [e39p1 baseless 内容哈希跳过 2026-11-06] 无基准(baseless)推屏的"内容没变不闪屏"
//   机制。背景: PhoneTransferActivity 等 baseless 页面在状态文案未变时仍有冗余
//   requestUpdate 到达 displayBuffer, baseless 分支每次都整帧 FULL_REFRESH(白/黑闪),
//   造成"内容没变也闪一下"。方案: 推屏前对 frameBuffer 全帧做 FNV-1a 32 位哈希, 与
//   上次成功推屏的哈希比对 —— 逐字节相同且无强制清屏标志时整帧跳过(return, 不闪)。
//
//   存储位置: .rtc.noinit 段(RTC 慢速内存, 不占 dram0.bss/.data/.noinit —— 规避
//   DRAM 铁律: 新增全局/静态变量违规)。RTC 内存在深睡/软重启(ESP.restart)后保留,
//   而双稳态 e-ink 断电也保留画面 → 深睡唤醒后哈希与屏上内容仍然对应, 无需特殊处理。
//   有效性由 s_blHashMagic 哨兵保证: 魔数不匹配(首次上电/冷启动 RTC 随机值)即视为
//   无基线, 正常推屏一次并建立哈希。
// ============================================================================

// 上次成功推屏帧的哈希 + 有效性哨兵(RTC 段, 深睡/软重启保留, 上电随机)
static uint32_t s_blContentHash;
static uint32_t s_blHashMagic;
constexpr uint32_t kBlHashMagicValid = 0x424C415AU;  // 'BLAZ' (BaseLess A Z) 有效哨兵

// 【作用】对整块帧缓冲计算 FNV-1a 32 位内容哈希, 用于判断"这次要推的画面和屏上
//   已经显示的画面是否逐字节相同"。
// 【入参】buf: 帧缓冲指针(必须已是逻辑态, 与存取两侧的调用点保持同一状态约定);
//   size: 字节数(e39p1 = 52992)。
// 【返回值】uint32_t 哈希值(碰撞概率 ~1/2^32, 对"内容是否相同"判断足够)。
uint32_t blFrameHash(const uint8_t* buf, uint32_t size) {
  uint32_t h = 2166136261U;               // FNV-1a 32 位偏移基准
  for (uint32_t i = 0; i < size; ++i) {   // 52992 字节 @240MHz 约 0.3ms, 可忽略
    h ^= buf[i];
    h *= 16777619U;                       // FNV-1a 32 位质数
  }
  return h;
}

// 作用: 使哈希基线失效(下一次 baseless 推屏不再跳过, 正常刷一次并重建基线)。
//   所有"非 baseless 路径改写了屏上内容"的推屏点都必须调用 —— 此时屏上画面与
//   frameBuffer 不再对应, 旧哈希失去意义。
inline void blHashInvalidate() { s_blHashMagic = 0; }
}  // namespace

FreeInkDisplay::FreeInkDisplay(int8_t sclk, int8_t mosi, int8_t cs, int8_t dc, int8_t rst, int8_t busy)
    : _pins{sclk, mosi, cs, dc, rst, busy}, frameBuffer(nullptr)
#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
      ,
      frameBufferActive(nullptr)
#endif
{
}

void FreeInkDisplay::setDisplayX3() {
  _panelSel = PanelSel::X3;
  // Swap the active profile to X3's sibling so resolution (and any board-level
  // reads, e.g. touch mapping) come from BoardProfile, like every other device.
  // Called before begin(), so the X3 driver singleton sees 792x528 at construction.
  // If the boot probe already selected the UC8279 X3 sibling, keep it — both
  // X3 profiles route through PanelSel::X3 and share their geometry.
  if (BoardConfig::ACTIVE.board != BoardConfig::Board::XteinkX3Uc8279) {
    BoardConfig::selectDevice(BoardConfig::Board::XteinkX3);
  }
  displayWidth = X3_DISPLAY_WIDTH;
  displayHeight = X3_DISPLAY_HEIGHT;
  displayWidthBytes = X3_DISPLAY_WIDTH_BYTES;
  bufferSize = X3_BUFFER_SIZE;
}

void FreeInkDisplay::setDisplayM5PaperColor() {
  _panelSel = PanelSel::M5;
  // Landscape memory layout (panel is physically 600x400).
  displayWidth = 600;
  displayHeight = 400;
  displayWidthBytes = 600 / 8;
  bufferSize = static_cast<uint32_t>(displayWidthBytes) * displayHeight;
}

void FreeInkDisplay::selectDriver() {
  // Selection is purely _panelSel + the linked FREEINK_DRIVER_* set — no device
  // names. Multi-driver C3 builds pick X3 vs X4 via setDisplayX3(); single-driver
  // builds (M5/Murphy/de-link/LilyGo) fall through to the one linked driver below.
  switch (_panelSel) {
#if FREEINK_DRIVER_M5_OFFICIAL || FREEINK_DRIVER_ED2208
    case PanelSel::M5:
#if FREEINK_DRIVER_M5_OFFICIAL
      _driver = &m5OfficialDriver();  // M5 official M5GFX backend
#else
      _driver = &ed2208M5Driver();    // fast hand-rolled ED2208 backend
#endif
      break;
#endif
#if FREEINK_DRIVER_UC8253_X3 || FREEINK_DRIVER_UC8279
    case PanelSel::X3:
      // Two X3 production runs share the panel selection: the original UC8253
      // and the newer UC8279d. Which one is running was decided before begin()
      // (XteinkDetect display probe -> selectDevice), so route on the ACTIVE
      // profile's controller here.
#if FREEINK_DRIVER_UC8279
      if (BoardConfig::ACTIVE.displayController == BoardConfig::DisplayController::UC8279) {
        _driver = &uc8279Driver();
        break;
      }
#endif
#if FREEINK_DRIVER_UC8253_X3
      _driver = &uc8253X3Driver();
#endif
      break;
#endif
    case PanelSel::X4:
    default:
#if FREEINK_DRIVER_SSD1677
      _driver = &ssd1677Driver();
#elif FREEINK_DRIVER_UC8253_MURPHY
      _driver = &uc8253MurphyDriver();
#elif FREEINK_DRIVER_M5_OFFICIAL
      _driver = &m5OfficialDriver();
#elif FREEINK_DRIVER_ED2208
      _driver = &ed2208M5Driver();
#elif FREEINK_DRIVER_UC8253_X3
      _driver = &uc8253X3Driver();
#elif FREEINK_DRIVER_LGFX_EPD
      _driver = &lgfxEpdDriver();
#elif FREEINK_DRIVER_IT8951
      _driver = &it8951Driver();
#elif FREEINK_DRIVER_SSD1680
      _driver = &uc8279Driver();
#elif FREEINK_DRIVER_SSD1680_42
      _driver = &ssd1680_42Driver();
#endif
      break;
  }
}

void FreeInkDisplay::begin() {
  // [2026-11-09 黑基准 RST 跟踪] begin() 内部必走驱动 begin() = RST 脉冲 + sendConfig
  //  (screenPowerOn/boot 路径), 控制器 RAM(0x10 黑基准)失效 → 置位, 黑基分支据此重建。
  //  [2026-11-10] 置位仅在黑基编译开关下进行(唯一消费点 = 黑基分支); 开关关闭时不置位,
  //  避免成员成为无人消费的死状态。
#ifdef FLASH_SOFT_DU
  _panelResetPending = true;
#endif
  selectDriver();
#ifdef FLASH_SOFT_DU
  // [2026-11-10 黑基常开化 / 2026-11-17 扩展到 E39P1_42] FLASH_SOFT_DU 下黑基差分成为全局默认
  //   刷新机制(_prevFb 退休): 每次 begin()(冷启动 / screenPowerOn 唤醒)幂等确保开启。
  //   [2026-11-17] 原判定 isE39P1() 漏了 E39P1_42 —— 其 SSD1680_42 驱动本轮已补齐黑基常驻
  //   (setSkipOldRamWrite override + LUT_DU_42_BLACKBASE + 哨兵识别), 具备 old/new 双 RAM 的
  //   等价能力(0x10 恒黑 + 加强黑驱), 故一并纳入 isE39P1Family()。必须与下方 :297 的 _prevFb
  //   分配门控【成对修改】: 只改分配不改这里 → 4.2" 开机不在黑基却无 _prevFb → 每帧 GC 黑闪;
  //   只改这里不改分配 → 白占 52KB 拿不到内存收益。两处同改才实现"黑基 + 释放 _prevFb"。
  //   置位后各界面既有的 setBlackBaseMode(true) 因幂等早退不重置 established(台账无缝延续);
  //   开机后第一次推屏走建立帧(0x10 写黑 + GC), 替代原 _firstDisplaySinceBoot 的白底全清,
  //   冷启动黑闪次数不变。唤醒路径: begin() 的 RST 已置 _panelResetPending → 本帧消费转建立帧;
  //   若断屏期间内容未变则命中静默建立(零闪, 仅 e39p1, 4.2" 走普通建立帧)。
  if (BoardConfig::isE39P1Family() && !_blackBaseMode && _driver) {
    _blackBaseMode = true;
    _blackBaseEstablished = false;
    // 作用: 通知驱动 prev==nullptr 时跳过 old RAM(0x10)写入(黑基准常驻不重写), 与
    //   setBlackBaseMode(true) 内部同款(此处不能直接调它: 幂等早退在 _blackBaseMode 已相等时
    //   生效, 而此刻正是首次置位, 且 begin() 早于上层任何调用)。
    _driver->setSkipOldRamWrite(true);
    Serial.printf("[EPD] blackBase always-on (FLASH_SOFT_DU)\n");
  }
#endif

  // External-library drivers (e.g. M5GFX) own the SPI/display hardware; only
  // bring up FreeInk's bus for native controller drivers.
  if (!_driver->usesExternalBus()) {
    // Pins come from the active board profile (set by selectDriver()/setDisplayX3),
    // not the constructor args — same source the IT8951 driver already uses, so one
    // binary drives whichever panel is runtime-selected and per-board pins (incl.
    // the EPD power-enable) are always correct. The ctor _pins are legacy and unused
    // here; a consumer no longer needs to know the panel's wiring.
    const auto& d = BoardConfig::ACTIVE.display;
    const EpdPins pins{d.sclk, d.mosi, d.cs, d.dc, d.rst, d.busy, d.powerEnable};
    _bus.begin(pins, _driver->spiHz(), _driver->busyPolarity(), _driver->spiMiso(), _driver->coCs(),
               _driver->spiMode());
  }

  const PanelGeometry geom = _driver->geometry();
  displayWidth = geom.width;
  displayHeight = geom.height;
  displayWidthBytes = geom.widthBytes;
  bufferSize = geom.bufferSize;

  // Heap-backed framebuffer(s) on every build — allocate once. MAX_BUFFER_SIZE
  // covers the largest panel in this build (one panel for a single-device
  // M5Paper bin). PSRAM-first where available, internal RAM otherwise; heap
  // rather than static storage so tight-DRAM hosts can lend the buffer out
  // via releaseBuffers()/reallocBuffers().
  if (!frameBuffer0) frameBuffer0 = allocFrameBufferStorage();
#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
  if (!frameBuffer1) frameBuffer1 = allocFrameBufferStorage();
#endif

  frameBuffer = frameBuffer0;
  if (frameBuffer0) memset(frameBuffer0, 0xFF, bufferSize);
#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
  frameBufferActive = frameBuffer1;
  if (frameBuffer1) memset(frameBuffer1, 0xFF, bufferSize);
#else
  // [e39p1 差分刷新 2026-08-03] 单缓冲只有一块帧缓冲，额外分配「上一帧」基准块。
  // [e39p1 断电保留差分基准 2026-08-19] 仅在「首次分配(冷启动)」时把 _prevFb 清白；
  //   本机断电节能只断面板 GPIO, ESP32 的 DRAM 仍存活, resume 时 _prevFb 已存在且 == 断电前最后一帧
  //   (与物理面板残留画面一致)。若 begin() 每次都清白 _prevFb, 差分基准会与面板错位 → 选中框等残影累积。
  //   故把 memset 收进「!_prevFb 首次分配」判断内: 冷启动清白(等价干净首绘), resume 复用旧块则保留,
  //   下一次差分 DU 刷新即可正确比对(旧框: 旧帧有→新帧无=变化→被擦除), 全程不黑闪。
  if (!_prevFb) {
#ifndef FLASH_SOFT_DU
    _prevFb = allocFrameBufferStorage();
    if (_prevFb) memset(_prevFb, 0xFF, bufferSize);  // 仅冷启动首次分配时清白；resume 复用保留旧基准
#else
    // [2026-11-10 黑基常开化 / 2026-11-17 扩展到 E39P1_42] e39p1 家族不再预分配 52KB 差分基准
    //   —— 黑台账(控制器 0x10 恒黑)就是差分基准, 52KB 全程退休(仅此一处静态预分配被移除;
    //   图像查看器豁免会话经 ensurePrevFrameBuffer 按需分配, 会话结束回收)。
    //   [2026-11-17] 原判定 isE39P1() 漏了 E39P1_42: 4.2" 帧缓冲 48000B 一直被白占, 实机
    //   largest 仅 43.9~45.9KB(EPUB 60KB 闸门进不去 → 闪回主页)。其驱动本轮已补齐黑基常驻,
    //   故改用 isE39P1Family() 一并退休 _prevFb。必须与上方 :235 的黑基常开门控成对修改。
    //   其它面板保持原分配, 行为不变。
    if (!BoardConfig::isE39P1Family()) {
      _prevFb = allocFrameBufferStorage();
      if (_prevFb) memset(_prevFb, 0xFF, bufferSize);
    }
#endif
  }
#endif

  _driver->begin(_bus);
}

// ============================================================================
// Framebuffer composition (facade-owned; no driver involvement)
// ============================================================================

void FreeInkDisplay::clearScreen(uint8_t color) const { memset(frameBuffer, color, bufferSize); }

void FreeInkDisplay::drawImage(const uint8_t* imageData, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                               bool fromProgmem) const {
  if (!frameBuffer) return;
  // 1bpp 行步长必须用【向上取整】(w+7)/8, 与 produceOutput/CoverImage 的打包约定一致。
  //   原 w/8(向下取整) 在 w 非 8 倍数(如 179)时每行少读 1 字节, 行间错位累加成斜纹。
  const uint16_t imageWidthBytes = (w + 7) / 8;
  for (uint16_t row = 0; row < h; row++) {
    const uint16_t destY = y + row;
    if (destY >= displayHeight) break;
    const uint32_t destOffset = static_cast<uint32_t>(destY) * displayWidthBytes + (x / 8);
    const uint32_t srcOffset = static_cast<uint32_t>(row) * imageWidthBytes;
    for (uint16_t col = 0; col < imageWidthBytes; col++) {
      if ((x / 8 + col) >= displayWidthBytes) break;
      frameBuffer[destOffset + col] =
          fromProgmem ? pgm_read_byte(&imageData[srcOffset + col]) : imageData[srcOffset + col];
    }
  }
}

void FreeInkDisplay::drawImageTransparent(const uint8_t* imageData, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                                          bool fromProgmem) const {
  if (!frameBuffer) return;
  const uint16_t imageWidthBytes = (w + 7) / 8;  // 向上取整, 同 drawImage
  for (uint16_t row = 0; row < h; row++) {
    const uint16_t destY = y + row;
    if (destY >= displayHeight) break;
    const uint32_t destOffset = static_cast<uint32_t>(destY) * displayWidthBytes + (x / 8);
    const uint32_t srcOffset = static_cast<uint32_t>(row) * imageWidthBytes;
    for (uint16_t col = 0; col < imageWidthBytes; col++) {
      if ((x / 8 + col) >= displayWidthBytes) break;
      const uint8_t srcByte = fromProgmem ? pgm_read_byte(&imageData[srcOffset + col]) : imageData[srcOffset + col];
      frameBuffer[destOffset + col] &= srcByte;  // only black pixels are drawn
    }
  }
}

void FreeInkDisplay::setFramebuffer(const uint8_t* bwBuffer) const { memcpy(frameBuffer, bwBuffer, bufferSize); }

void FreeInkDisplay::setInverted(const bool inverted) {
  if (_inverted == inverted) return;
  syncPendingAsync();
  _inverted = inverted;
  _inversionDirty = true;
  _shadowValid = false;
  _redRamSynced = false;
}

bool FreeInkDisplay::toggleInverted() {
  setInverted(!_inverted);
  return _inverted;
}

#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
void FreeInkDisplay::swapBuffers() {
  // When the secondary buffer has been released, frameBufferActive is null.
  // Swapping would set frameBuffer to null and corrupt every subsequent pixel
  // write. The driver already handles prev==nullptr correctly (X3 ignores it;
  // X4 re-seeds both BW and RED controller RAM after the refresh), so keeping
  // frameBuffer on the same allocation is correct here.
  if (!frameBufferActive) return;
  uint8_t* temp = frameBuffer;
  frameBuffer = frameBufferActive;
  frameBufferActive = temp;
}

FreeInkDisplay::RefreshMode FreeInkDisplay::resolveReleasedMode(RefreshMode mode) const {
  // Mirror open-x4 EInkDisplay::triggerDisplay's FAST->HALF downgrade. Only the X4
  // (SSD1677) differential keeps its previous-frame baseline in host-managed RED RAM;
  // once the secondary buffer is released there is no host copy to write into RED, so a
  // FAST refresh would diff the new frame against whatever RED still holds. Keep FAST
  // only when the caller opted into diffing against the controller's retained RED plane
  // (setSingleBufferFastDiff(true) — valid only if RED was seeded before the release, see
  // syncRedRamFromFrameBuffer). Otherwise downgrade to a self-contained HALF that writes
  // both planes and cannot ghost off a stale baseline. X3 keeps its baseline in the
  // controller (DTM1) and M5 uses a different model, so a host-side release never
  // degrades their fast path — no downgrade there.
  if (mode == FAST_REFRESH && _panelSel == PanelSel::X4 && !frameBufferActive && !_singleBufferFastDiff) {
    return HALF_REFRESH;
  }
  return mode;
}
#endif

void FreeInkDisplay::syncWriteBufferFromActive() const {
#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
  if (frameBuffer && frameBufferActive) memcpy(frameBuffer, frameBufferActive, bufferSize);
#endif
}

uint8_t* FreeInkDisplay::allocFrameBufferStorage() const {
  // MEMFIX-PORT: runtime-sized framebuffer (~4-5 KB on X4); portable SDK change
  // Sized to the RUNTIME panel, not MAX_BUFFER_SIZE: the dual-panel C3 binary
  // otherwise pays the largest panel's size on every board (X4 measured a
  // 53.2 KB block for its 48.0 KB framebuffer — 5.2 KB of dead slack in the
  // heap map). Panel selection (setDisplayX3) precedes begin(), and every
  // caller runs after geometry is seeded, so bufferSize is final here.
#if FREEINK_FB_PSRAM
  uint8_t* buf = static_cast<uint8_t*>(heap_caps_malloc(bufferSize, MALLOC_CAP_SPIRAM));
  if (buf) return buf;
#endif
  return static_cast<uint8_t*>(malloc(bufferSize));
}

void FreeInkDisplay::releaseBuffers() {
#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
  // The secondary block is in the host's hands — freeing it here would be a
  // use-after-free and would orphan _secondaryLent. returnSecondaryBuffer() first.
  if (_secondaryLent) return;
#endif
  syncPendingAsync();  // a refresh in flight was fed from these buffers
  free(frameBuffer0);
  frameBuffer0 = nullptr;
  frameBuffer = nullptr;
#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
  free(frameBuffer1);
  frameBuffer1 = nullptr;
  frameBufferActive = nullptr;
#endif
  // The lazily-allocated async baseline is framebuffer-sized too; hand it
  // back as well. It re-allocates (and re-seeds) on the next async display.
  free(_asyncShadow);
  _asyncShadow = nullptr;
  _shadowValid = false;
}

bool FreeInkDisplay::reallocBuffers() {
#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
  // While lent, frameBuffer0/1 still hold the block, so the slot checks below
  // would reattach it as frameBufferActive and memset the borrower's scratch.
  if (_secondaryLent) return false;
#endif
  if (!frameBuffer0) frameBuffer0 = allocFrameBufferStorage();
  if (!frameBuffer0) return false;
  frameBuffer = frameBuffer0;
  memset(frameBuffer0, 0xFF, bufferSize);
#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
  if (!frameBuffer1) frameBuffer1 = allocFrameBufferStorage();
  if (!frameBuffer1) return false;
  frameBufferActive = frameBuffer1;
  memset(frameBuffer1, 0xFF, bufferSize);
#endif
  return true;
}

uint8_t* FreeInkDisplay::lendBuildStorage(uint32_t* sizeOut) {
  if (_buildLent || frameBuffer0 == nullptr) {
    if (sizeOut != nullptr) *sizeOut = 0;
    return nullptr;
  }
  syncPendingAsync();  // a refresh in flight was reading these bytes
  _buildLent = true;
  frameBuffer = nullptr;   // rendering is unavailable while the bytes are lent
  _shadowValid = false;    // controller baseline no longer matches
  if (sizeOut != nullptr) *sizeOut = bufferSize;  // full alloc is usable as scratch
  return frameBuffer0;     // the allocation itself is never freed, so it never moves
}

void FreeInkDisplay::returnBuildStorage() {
  if (!_buildLent) return;
  _buildLent = false;
  frameBuffer = frameBuffer0;
  if (frameBuffer0 != nullptr) memset(frameBuffer0, 0xFF, bufferSize);  // build clobbered it
  _shadowValid = false;
}

#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
// Secondary-buffer release/realloc is available on every dual-buffer build, not
// just PSRAM ones: CrossPoint's C3 (no PSRAM) lends the ~48-52 KB secondary
// buffer out of internal DRAM during chapter compilation. allocFrameBufferStorage()
// is PSRAM-first with a malloc fallback, so this is correct with or without PSRAM.
bool FreeInkDisplay::releaseSecondaryBuffer() {
  if (!frameBufferActive) return false;
  if (frameBufferActive == frameBuffer0) {
    free(frameBuffer0);
    frameBuffer0 = nullptr;
  } else {
    free(frameBuffer1);
    frameBuffer1 = nullptr;
  }
  frameBufferActive = nullptr;
  return true;
}

bool FreeInkDisplay::reallocSecondaryBuffer() {
  if (frameBufferActive) return true;
  if (_secondaryLent) return false;  // lent, not freed: returnSecondaryBuffer() is the only way back
  uint8_t** slot = (frameBuffer0 == nullptr) ? &frameBuffer0 : &frameBuffer1;
  *slot = allocFrameBufferStorage();
  if (!*slot) return false;
  frameBufferActive = *slot;
  // Best-effort seed with the last frame the host displayed: correct when the
  // caller reallocs before drawing the next page (frameBuffer then still holds
  // the on-screen frame), and it gives windowed updates a sane prev. But the
  // host may have scribbled or cleared the framebuffer since the last refresh
  // (blocking section builds warm image caches + clearScreen before this), so
  // the seed is UNPROVEN as a differential baseline — arm the one-shot below
  // so the next full-frame FAST diffs against the controller's retained RED
  // plane instead of pushing this copy into RED. Diffing a new page against a
  // wrong baseline leaves undriven pixels: a baked-in ghost of whatever the
  // panel showed (e.g. the indexing popup) on every section crossing. (open-x4
  // avoided this by skipping the RED write while _redRamSynced; FreeInk's
  // driver always writes RED from prev, so prev must never be trusted here.)
  if (frameBuffer) {
    memcpy(frameBufferActive, frameBuffer, bufferSize);
  } else {
    memset(frameBufferActive, 0xFF, bufferSize);
  }
  _redBaselineAuthoritative = true;
  return true;
}

const uint8_t* FreeInkDisplay::consumePrevFrameFor(RefreshMode effectiveMode) {
  const uint8_t* prev = frameBufferActive;
  if (_redBaselineAuthoritative) {
    // One-shot (see the header): after reallocSecondaryBuffer() the secondary
    // is unproven; the controller's RED RAM is the only trustworthy baseline.
    // FAST diffs against it via the prev==nullptr single-buffer path; non-fast
    // modes rewrite RED absolutely, so either way the baseline is
    // re-established and the flag can drop.
    _redBaselineAuthoritative = false;
    if (effectiveMode == FAST_REFRESH && prev != nullptr) {
      prev = nullptr;
    }
  }
  return prev;
}

bool FreeInkDisplay::hasSecondaryBuffer() const { return frameBufferActive != nullptr; }

uint8_t* FreeInkDisplay::borrowSecondaryBuffer(size_t* size) {
  if (!frameBufferActive || _secondaryLent) return nullptr;
  // A deferred refresh is still reading these bytes (the last displayStart +
  // swap parked the displayed frame here; X3's post-waveform DTM1 sync reads
  // it in displayFinish). Drain before the host scribbles — same reason
  // lendBuildStorage() syncs before lending the primary.
  syncPendingAsync();
  _secondaryLent = frameBufferActive;
  frameBufferActive = nullptr;  // single-buffer mode, same as releaseSecondaryBuffer()
  if (size) *size = bufferSize;
  return _secondaryLent;
}

bool FreeInkDisplay::returnSecondaryBuffer() {
  if (!_secondaryLent) return false;
  frameBufferActive = _secondaryLent;
  _secondaryLent = nullptr;
  // Identical post-restore handling to reallocSecondaryBuffer(): the scratch
  // user clobbered the contents, so seed from the live framebuffer and arm the
  // one-shot so the next FAST diffs against the controller's retained RED.
  if (frameBuffer) {
    memcpy(frameBufferActive, frameBuffer, bufferSize);
  } else {
    memset(frameBufferActive, 0xFF, bufferSize);
  }
  _redBaselineAuthoritative = true;
  return true;
}
#endif  // !EINK_DISPLAY_SINGLE_BUFFER_MODE

// ============================================================================
// Panel operations (delegated to the active driver)
// ============================================================================

void FreeInkDisplay::syncPendingAsync() {
  // Single pending state: any deferred refresh — X4 async fire or X3 split —
  // completes through the driver's displayFinish(), which waits out the
  // waveform (ISR edge wait, done-level fast path) and runs any post-waveform
  // pipeline (X3 DTM1 sync + conditioning). A plain waitBusy would skip that
  // and leave the controller mid-pipeline.
  if (!_refreshPending) return;
#ifdef EINK_DISPLAY_SINGLE_BUFFER_MODE
  _driver->displayFinish(_bus, frameBuffer);
#else
  _driver->displayFinish(_bus, frameBufferActive ? frameBufferActive : frameBuffer);
#endif
  _refreshPending = false;
}

bool FreeInkDisplay::supportsAsyncRefresh() const {
  return !_inverted && !_inversionDirty && _driver != nullptr && _driver->supportsAsyncDisplay();
}

bool FreeInkDisplay::refreshBusy() {
  // Does NOT clear the pending state on completion: the driver's post-waveform
  // work (X3 DTM1 sync) must run through displayFinish(). When this returns
  // false, call waitRefreshComplete() (or any blocking display op) to drain it.
  return _refreshPending && _bus.isBusy();
}

void FreeInkDisplay::forceFullClearNext() {
  // [e39p1 强制全清 2026-08-05] ActivityManager 在 Activity 切换时调用：置位标志，
  // 下一次 displayBuffer 会清白 _prevFb + 强制 FULL_REFRESH(LUT_GC 真·全清)，闪一下根治重影。
  _forceFullClear = true;
  // [2026-10-27 周期黑闪] 同步置 _forceGcNext: baseless 降级分支据此跳过白刷 → LUT_GC 黑闪全清
  //   (非 baseless 路径仍由上方 _forceFullClear 走 GC 分支; 两条路径一致)。
  _forceGcNext = true;
}

void FreeInkDisplay::forceSoftClearNext() {
  // [2026-10-22 白刷] 复用 forceFullClearNext 的"清白基准 + 强制全清"分支(_forceFullClear),
  //   再调 _driver->armSoftClearNext() 预约白侧波形: 支持的面板该次全清不黑闪, 未覆写的面板
  //   钩子为空实现 → 退化为普通 GC 黑闪, 行为与 forceFullClearNext 完全一致。
  //   [2026-10-22 v2.1 生效] LUT_SOFT = LUT_GC 5 字节差(全组 row0 B1 砍 22 帧不驱 padding,
  //   极性位全厂商原值, 每组 62→40 帧), UC8279(e39p1) 的 soft 预约真实走白刷: 整屏白闪
  //   ~600ms 过渡(原 GC 黑闪 880ms)。表定义见 Uc8279Driver.cpp。注意: 异步 displayBufferAsync
  //   分支若消费 _forceFullClear 不会读到驱动侧预约(驱动标志未被消费则留到下一次 GC 分支)。
  _forceFullClear = true;
  _driver->armSoftClearNext();
}

void FreeInkDisplay::forceDeepClearNext() {
  // [2026-11-06 深度清屏] 复用 forceFullClearNext 的"清白基准 + 强制全清"分支(_forceFullClear),
  //   再调 _driver->forceDeepClearNext() 预约深度波形: UC8279(e39p1) 该次全清改走 LUT_GC_DEEP
  //   (WW 组白恢复 24→56 帧, ~1292ms), 用于单遍 GC 清不动的累积残影(EPUB 退出场景)。
  //   未覆写钩子的面板为空实现 → 退化为普通 GC 黑闪, 行为与 forceFullClearNext 完全一致。
  _forceFullClear = true;
  _driver->forceDeepClearNext();
}

void FreeInkDisplay::forceDoubleClearNext() {
  // [2026-11-06 双遍清屏] 复用 forceDeepClearNext 的预约机制(_forceFullClear 清白基准 + 强制全清),
  //   但驱动档位改为 2: 该次全清拆成两遍独立刷新 —— 白刷 LUT_SOFT → 0x02 断电静置 200ms →
  //   黑刷 LUT_GC_DEEP(执行细节在 UC8279Driver::display() 尾部 doublePending 块)。
  //   实证背景: 单遍 GC/GC_DEEP(v1 过冲版与 v2 对称版)用户实测均仍撤场噪点 → 新假设 =
  //   撤场后需要"无场静置 + 二次驱动钉死"。未覆写钩子的面板退化为普通 GC 黑闪。
  _forceFullClear = true;
  _driver->forceDoubleClearNext();
}

void FreeInkDisplay::runLutExperimentSuite() {
  // [2026-10-22 LUTEXP] 仅 e39p1(UC8279) 支持; 其它面板 no-op(日志提示后直接返回)。
  //   注意: 本方法直接操作驱动与 _bus, 绕过 displayBuffer 的 _prevFb/差分维护 —— 套件内每项
  //   都以 GC 恢复刷收尾, 结束后由调用方再做一次正常 forceFullClearNext+displayBuffer,
  //   facade 差分状态即完全回归一致。
  if (!BoardConfig::isE39P1()) {
    Serial.printf("[LUTEXP] unsupported panel (only e39p1/UC8279), skip\n");
    return;
  }
  _driver->runLutExperimentSuite(_bus, frameBuffer);
}

// [e39p1 baseless 全刷模式 2026-09-15] 进入/退出"无基准全刷"模式。
// 【作用】传书/热点类界面调用: 进入时释放 52KB _prevFb 并置 _baselessMode, 使 displayBuffer/Async
//   永远走 baseless FULL_REFRESH(全刷); 退出时仅清标志, 让下一界面首帧的 ensurePrevFrameBuffer
//   自动重建 _prevFb(全白基准), 配合 forceFullClearNext 无残影。
// 【入参】enabled —— true=进入无基准模式(释放+置位); false=退出(仅清标志, 不立即重建)。
// 【返回值】无。
void FreeInkDisplay::setBaselessMode(bool enabled) {
  if (enabled) {
    releasePrevFrameBuffer();  // 回收 52KB 内部 DRAM(幂等: _prevFb 已 null 时直接返回)
    _baselessMode = true;
    _whiteFlashCount = 0;      // [2026-10-31] 进入无基准模式: 重置白刷计数, 从首帧起算干净的 白→黑 周期
    _whiteFlashPeriod = kWhiteFlashPeriodDefault;  // [2026-11-06] 重置白刷周期为默认(0=每帧黑刷); EPUB 须在调用本函数后 setWhiteFlashPeriod(7) 覆盖
  } else {
    _baselessMode = false;     // 复位; 下次 displayBuffer 的 ensure 会按需重建 _prevFb
    // [2026-11-06 内容哈希] 退出 baseless 后屏上画面虽仍是最后一帧, 但后续走差分路径,
    //   面板内容很快脱离哈希基线的管辖 —— 统一作废, 下次再进 baseless 时重建基线。
    blHashInvalidate();
  }
}

// 【作用】设置 baseless 降级分支的白刷周期(每 N 次白刷后第 N+1 次改黑刷), 用于按活动调整黑刷频率。
//   默认 kWhiteFlashPeriodDefault(=0, 每帧黑刷); EPUB 阅读器 onEnter 在 setBaselessMode(true) 之后调
//   setWhiteFlashPeriod(7) 保留阅读期白刷; 其它 baseless 活动(PhonePush/CloudBookDownload/VRCode/
//   SystemUpdate/传书页)不再调用(=0, 全黑刷)。
// 【入参】period —— 新的白刷周期; 0 = 每帧都黑刷(禁白刷, baseless 分支 ++count>0 恒真);
//           正整数 = 每 period 次白刷后第 period+1 次黑刷; 负值被钳到默认 0(等效全黑)。
// 【返回值】无。
void FreeInkDisplay::setWhiteFlashPeriod(int period) {
  // [2026-11-06] 原实现把 <=0 一律钳回默认 4; 现 0 有明确语义(恒黑刷), 仅负值钳默认。
  _whiteFlashPeriod = (period >= 0) ? period : kWhiteFlashPeriodDefault;
}

// 【作用】[2026-11-07 黑基准差分] EPUB 深色模式专用"纯黑即默认页"刷新模式(完整语义见
//   FreeInkDisplay.h 同名声明注释)。本函数只做三件事: 置模式标志 / 复位建立标志(要求下一次
//   displayBuffer 走建立帧) / 通知驱动 prev==nullptr 时跳过控制器 old RAM(0x10) 写入。
//   实际的"0x10 写黑 + GC 驱黑"发生在 displayBuffer 的黑基分支建立帧(惰性, 上层置位后第一次
//   推屏时执行, 届时帧缓冲里已是深色内容帧, 一次刷新同时完成 写黑基准 + 清旧画面 + 落内容)。
// 【入参】enabled —— true=进入(须已 setBaselessMode(true), 本模式不使用 _prevFb);
//                  false=退出(恢复驱动默认 old RAM 写全白语义, 下一界面 forceFullClearNext
//                  全清重建白底, 与常规 baseless 退出路径一致)。
// 【返回值】无。
// 【边界】仅 e39p1 家族(UC8279 old/new 双 RAM 结构)生效; 其它面板 no-op(保持 baseless 行为)。
//   重复调用同值幂等(直接 return, 不复位建立标志——避免会话中途被误复位重闪一次)。
void FreeInkDisplay::setBlackBaseMode(bool enabled) {
#ifndef FLASH_SOFT_DU
  // [2026-11-10 编译开关 FLASH_SOFT_DU] 未定义时本函数整体 no-op —— 黑基准差分对上层完全
  //   不可见: _blackBaseMode 恒 false → displayBuffer 黑基分支(L791)/静默建立/LUT_DU_BLACKBASE
  //   选择(Uc8279Driver, 同开关剔除)全部不触发; main.cpp 空闲断屏门控 isBlackBaseMode() 恒 false
  //   → 恢复 5s 断屏; 各界面"黑刷"回到黑基接入前的默认 LUT_GC 全清黑闪(与接入前固件行为一致)。
  //   调用方(EPUB/传书×3/升级/扫码页)代码零改动、零编译警告((void)enabled 消 unused 参数)。
  (void)enabled;
  return;
#endif
  if (enabled == _blackBaseMode) return;
  if (enabled && !BoardConfig::isE39P1Family()) return;  // 仅 UC8279 家族支持
  _blackBaseMode = enabled;
  _blackBaseEstablished = false;  // (重)进入都要求下一次 displayBuffer 重建黑基准
  if (_driver) {
    // 作用: 通知驱动 prev==nullptr 时【跳过】控制器 old RAM(0x10) 写入(黑基准恒黑不重写);
    //   退出模式时传 false 恢复默认(prev==nullptr 写全白, 常规 baseless 路径语义不变)。
    _driver->setSkipOldRamWrite(enabled);
  }
  Serial.printf("[EPD] blackBaseMode=%d\n", (int)enabled);
}

void FreeInkDisplay::clearToBlack() {
  // [e39p1 切换纯黑屏 2026-08-06] ActivityManager 在 Activity 切换时调用：置位标志，
  // 下一次 displayBuffer 会先显示一块纯黑屏(帧缓冲填全黑 + 差分基准填全白 → LUT_GC 的 BW 组
  // 0x8E/0x8A bit7=1 强黑驱动把整屏像素驱成纯黑)，随后由 forceFullClearNext 决定新 Activity 走
  // GC/DU 渲染。把切换过渡的「灰白闪」改成「干净的纯黑屏」。非 e39p1 走普通全清兜底。
  if (BoardConfig::isE39P1()) {
    _forceBlackScreen = true;
  } else {
    displayBuffer(FULL_REFRESH);  // 其它面板：直接全清(不保证纯黑)
  }
}

// [e39p1 低内存救急 2026-08-31] 释放「差分基准帧缓冲」_prevFb，回收 52992B(51.75KB) 内部 DRAM。
//   设计要点见 FreeInkDisplay.h 中同名声明的注释。这里补充实现层面的两点：
//   1) 只在本编译单元真的存在 _prevFb 时才动作(双缓冲 X3 构建无此成员，直接返回)；
//   2) 释放后置 nullptr —— 所有引用点要么已有 null 检查，要么由 displayBuffer() 入口的
//      ensurePrevFrameBuffer() 兜底，不会出现悬空指针。
void FreeInkDisplay::releasePrevFrameBuffer() {
#ifdef EINK_DISPLAY_SINGLE_BUFFER_MODE
  if (_prevFb) {
    free(_prevFb);
    _prevFb = nullptr;
    Serial.printf("[EPD] releasePrevFrameBuffer: freed %u bytes\n", (unsigned)bufferSize);
  }
#endif
}

// [e39p1 低内存救急 2026-08-31] 重建被释放的 _prevFb。幂等：已存在则直接返回 true。
//   重建内容一律填全白(0xFF)，与 begin() 的冷启动行为一致；调用方需配合 forceFullClearNext()
//   强制一次 GC 全清，才能让面板与这个"全白基准"重新对齐，否则差分会残留上一帧画面。
// 【返回值】true = 可用(已存在或新分配成功)；false = 分配失败(调用方应放弃本帧刷新)。
bool FreeInkDisplay::ensurePrevFrameBuffer() {
#ifdef EINK_DISPLAY_SINGLE_BUFFER_MODE
#ifdef FLASH_SOFT_DU
  // [2026-11-10 黑基常开化] 黑基模式下黑台账(控制器 0x10 恒黑)就是差分基准 —— 永不重建 _prevFb:
  //   返回 true = "基准已就绪"(语义成立), 各页 onExit 的 ensure+全清恢复范式不会误入
  //   silentRestart 兜底, 52KB 全程退休。图像查看器/BmpViewer 豁免路径先 setBlackBaseMode(false)
  //   再进来, 不命中本分支 → 真实分配。
  //   [2026-11-16 v2] 曾试过"黑基下分配 52KB scratch 池"供图片解压, 用户否决(堆太紧)撤回;
  //   图片解压改走渲染前借主帧缓冲(见 EpubReaderActivity::renderContents), 本分支保持不分配。
  if (_blackBaseMode) return true;
#endif
  if (_baselessMode) return false;  // 无基准模式: 永不重建 _prevFb, 让 displayBuffer 走 baseless 全刷
  if (_prevFb) return true;
  _prevFb = allocFrameBufferStorage();
  if (_prevFb) {
    memset(_prevFb, 0xFF, bufferSize);
    Serial.printf("[EPD] ensurePrevFrameBuffer: re-allocated %u bytes\n", (unsigned)bufferSize);
    // [2026-10-23] 重建的基准是全白, 与面板残留画面必然不齐 —— 此处自动预约一次强制全清对齐,
    //   不再依赖每个调用方记得手动 forceFullClearNext()(漏调即差分残影; 2026-10-23 切章 OOM
    //   修复后阅读器会经历"构建期释放 → 堆碎片化久未重建 → 某次翻页 heap 恢复后静默重建"
    //   的长周期, 中间任何一次自动 ensure 都可能被直接当差分基准用)。调用方若已预约
    //   forceSoftClearNext, 驱动侧白刷标志仍在, 该次全清走 LUT_SOFT; 否则普通 GC, 均幂等安全。
    _forceFullClear = true;
  }
  return _prevFb != nullptr;
#else
  return true;  // 双缓冲构建无 _prevFb 概念，视为"总是就绪"
#endif
}

// [e39p1 EPUB 图片解压适配 2026-09-22] 把 _prevFb 借给 buildscratch, 保持分配不 free。
// 【作用】buildscratch::lend(_prevFb, bufferSize) —— 将 52KB _prevFb 注册到 buildscratch 单槽, 供
//   InflateStream::init(true) 经 claim(43KB) 零堆占用地拿到 state+window 缓冲; 与 SleepActivity/
//   ImageViewer 借出"主帧缓冲"的同款机制, 区别仅在借出对象(这里是 _prevFb)。
// 【入参】无。
// 【返回值】bool —— true=_prevFb 存在并已借出; false=_prevFb 为 null(baseless 等), 不动作。
bool FreeInkDisplay::lendPrevFrameBufferStorage() {
#ifdef EINK_DISPLAY_SINGLE_BUFFER_MODE
  if (!_prevFb) return false;  // baseless 模式: _prevFb 本就为 null, 无法借出, 回退堆分配
  if (buildscratch::lentPtr()) return false;  // 单槽已被占用(如主帧缓冲正借出), 不争抢, 回退堆分配
  buildscratch::lend(_prevFb, bufferSize);
  return true;
#else
  return true;  // 双缓冲构建无 _prevFb, claim 不会命中, inflate 走堆
#endif
}

// [e39p1 EPUB 图片解压适配 2026-09-22] 注销 _prevFb 借出(不 free)。
// 【作用】buildscratch::reclaim() —— 仅当当前借出的正是本实例的 _prevFb 时才注销, 避免误伤其它借出
//   (如主帧缓冲的 FrameBufferLoan); _prevFb 仍保持分配, 内部残留 tinfl 状态/滑窗垃圾, 由后续
//   forceFullClearNext 在 displayBuffer 清白+全清+重存基准, 不残影。
// 【入参】无。
// 【返回值】无。
void FreeInkDisplay::returnPrevFrameBufferStorage() {
#ifdef EINK_DISPLAY_SINGLE_BUFFER_MODE
  if (buildscratch::lentPtr() == _prevFb) {
    buildscratch::reclaim();  // 仅注销本实例借出的 _prevFb, 不误伤其它借出
  }
#endif
}

void FreeInkDisplay::displayBuffer(RefreshMode mode, bool turnOffScreen) {
#if defined(SSD1677_PROBE_DEBUG) && SSD1677_PROBE_DEBUG
  Serial.printf("[EPD] displayBuffer mode=%d off=%d\n", (int)mode, (int)turnOffScreen);
#endif
  syncPendingAsync();
  // [e39p1 低内存救急 2026-08-31] 若上层为省内存调过 releasePrevFrameBuffer()，此处按需重建：
  //   本函数后续【所有】路径都依赖 _prevFb（invertBytes / memset / 传给 driver->display 共 6 处，
  //   其中两处 invertBytes 没有 null 检查）。在入口统一 ensure，一处解决全部引用点。
  // [e39p1 无基准降级全刷 2026-09-01] 重建失败(堆碎片化 largest<52KB)时不再放弃本帧，而是
  //   「直接用当前帧缓冲刷新」：
  //   * 把 frameBuffer 同时当 old/new 传给驱动(UC8279Driver::display 的 prev 为 null 时旧 RAM
  //     写全白、非 null 时写 prev —— 本路径传 frameBuffer 即旧 RAM=新帧, 全部像素 WW/BB)；
  //   * 强制 FULL_REFRESH(GC LUT + vcom 0x97)：GC 语义=所有像素(含 WW/BB)强驱到新值，
  //     old RAM 内容不参与最终结果(与 forceFullClear「基准清白→BB 也强驱」同一机制)，
  //     所以没有 _prevFb 也能把整屏刷成新帧 —— 典型场景: 下载期释放了 _prevFb、终帧时堆
  //     碎片化导致 52KB 重建失败，旧逻辑 skip 帧会让屏停在旧画面；
  //   * 不 DU 差分的原因: old==new 时 DU 下所有像素走 WW「不驱动」相位，屏完全不动；
  //   * 跳过所有 _prevFb 写操作(invert/memcpy/_forceBlackScreen/_forceFullClear 的 memset)；
  //     刷新后基准仍缺失，下一次 displayBuffer 会再尝试 ensure(内容=全白，需配
  //     forceFullClearNext 才能恢复干净差分)。
  // [2026-11-07 黑基准差分] EPUB 深色模式分支(见 setBlackBaseMode 注释)。必须挂在
  //   ensurePrevFrameBuffer() 的 baseless 降级分支【之前】: 本模式不使用 _prevFb, 也
  //   不消费白刷周期(_whiteFlashPeriod, 黑底下白刷会把整屏驱白再翻回黑, 视觉灾难)。
  //   刷新策略:
  //     建立帧(每会话第一次) = prev=kBlackOldRam(哨兵) → 驱动把控制器 old RAM 写全黑 +
  //       LUT_GC 强驱整屏到内容帧(黑底) —— 一次刷新同时 完成写黑基准 + 清进入前旧画面;
  //     常规帧 = prev=nullptr + 驱动 _skipOldRamWrite → 0x10 不写(黑基准常驻), LUT_DU
  //       差分对比 黑old vs 新帧: 黑底像素"黑→黑"不驱动(无白闪), 文字像素正常翻转;
  //     清屏帧(上层 forceFullClearNext 预约, 即 EPUB 周期残影清理) = 同常规帧但换
  //       LUT_GC: old RAM 仍黑不写, GC 把面板强驱回黑底新帧, 残影清掉且黑基准天然维持。
  if (_blackBaseMode && BoardConfig::isE39P1Family()) {
    // [2026-11-10 黑基常开化] 消费 clearToBlack 纯黑过渡预约(本分支不经过下方 normal 路径的
    //   _forceBlackScreen 块, 不消费会一直泄漏, 直到某个非黑基帧——如图像豁免页——突然推一帧
    //   全黑画布)。黑基差分的常规帧本身就是无闪过渡, 先推一帧纯黑再画新内容 = 多一次 GC 强驱,
    //   无收益。当前唯一生产者是 Activity 切换的 clearToBlack() 调用与 VRCode 两段式(后者已在
    //   FLASH_SOFT_DU 下整体跳过)。
    _forceBlackScreen = false;
    // [2026-11-09 黑基准 RST 失效修复] 空闲 5s 断屏(main.cpp screenPowerOff → 0x07/0xA5)后,
    //   下一次推屏经 screenPowerOn → display.begin() 走 RST 脉冲 + sendConfig —— RST 会把
    //   控制器 RAM(含 0x10 黑基准)打回不确定态。黑基模式却仍跳过 0x10 写入 → 后续每帧都拿
    //   垃圾 old RAM 做差分/GC 选组: DU 帧表现为新字浅灰 + 旧字残影(传书页 2026-11-09 实机),
    //   GC 帧表现为闪屏过程"乱码状"(组分配随机)。修复: begin()/deepSleep() 两个 RST 入口
    //   置位 _panelResetPending, 本帧消费 → 转为建立帧(0x10 重写全黑 + GC), 黑基准一次重建,
    //   后续帧恢复正常。注意时序: 驱动 display() 先 RST 再写 0x10, 建立帧天然自愈; EPUB 空闲
    //   >5s 后的首次翻页同样受益(此前同 bug, 偶发花屏/浅字)。main.cpp 空闲断屏门控:
    //   [2026-11-10 黑基常开化] FLASH_SOFT_DU 下恢复断屏(唤醒 begin() 置 _panelResetPending,
    //   内容未变走静默建立零闪); 未定义宏时黑基会话期间禁用(2026-11-09), 本跟踪作为绕过
    //   门控的异常 RST(USB/OTA/CMD:SCREENON)兜底。
    //   [实现注记] 刻意不用虚钩子查驱动 warm 态 —— 虚表中间插桩 + 增量编译槽位错位曾致
    //   isWarm 误派发 runLutExperimentSuite 而 crash(2026-11-09, 见 PanelDriver.h 注释)。
    if (_panelResetPending) {
      _blackBaseEstablished = false;
      _panelResetPending = false;
    }
    const bool establish = !_blackBaseEstablished;
    // [2026-11-09 静默建立(消灭同屏回闪)] 建立帧本意 = 0x10 写黑 + GC 强驱。但若此刻面板
    //   物理画面已与帧缓冲一致(哈希命中, 如冷启动首帧刚以 GC 刷过同一画面), GC 就是把
    //   同一画面再强驱一遍 → 用户看到的"Connecting 连刷两遍回闪"(2026-11-09 实机)。
    //   修复: 只向控制器 old RAM(0x10) 写全黑常量流建立黑基准, 【不写 0x13、不跑 LUT、
    //   不发 0x12】—— 面板双稳态保持现画面, 零闪。前置条件全部满足时才走:
    //     a) establish(基准未建立) 且无上层强制清屏预约(强制清屏意图优先);
    //     b) BoardConfig::isE39P1()(NZ12 UC8279 专用命令 0x10; E39P1_42 是 SSD1680_42
    //        不同控制器, 回退到普通建立帧路径);
    //     c) 哈希基线有效且内容逐字节相同(面板物理画面 = 帧缓冲)。
    //   控制器醒着的前提由框架保证(displayBuffer 时刻 onPreRender 已 screenPowerOn→begin,
    //   或上一帧 warm park 驻车); 驱动每帧的 0x10 写入同样发生在 0x04 上电之前
    //   (Uc8279Driver.cpp:743-765), 泵关闭态写 RAM 是既有常规操作。
    //   [实现注记] 刻意在 facade 直接写 0x10 而非给 PanelDriver 加虚方法 —— 虚表中间插桩
    //   + 增量编译槽位错位曾致 isWarm 误派发 runLutExperimentSuite 而 crash(2026-11-09);
    //   常量内容与行序无关, 线性 bus.data() 写入即可, 与驱动 sentinel 分支逐字节等价。
    if (establish && !_forceFullClear && !_forceGcNext && BoardConfig::isE39P1() &&
        s_blHashMagic == kBlHashMagicValid &&
        s_blContentHash == blFrameHash(frameBuffer, bufferSize)) {
      uint8_t blackChunk[64];  // 栈上 64B 分块(非 static: 不占 .bss, DRAM 铁律合规)
      memset(blackChunk, 0x00, sizeof(blackChunk));
      _bus.cmd(0x10);  // 作用: 选中控制器 old RAM(0x10) 写入窗口(与驱动 sentinel 分支一致)
      for (uint32_t off = 0; off < bufferSize; off += sizeof(blackChunk)) {
        const uint16_t n = (off + sizeof(blackChunk) <= bufferSize)
                               ? static_cast<uint16_t>(sizeof(blackChunk))
                               : static_cast<uint16_t>(bufferSize - off);
        _bus.data(blackChunk, n);  // 作用: 突发写 blackChunk(全黑常量流, 行序无关)
      }
      _blackBaseEstablished = true;
      _firstDisplaySinceBoot = false;
      _inversionDirty = false;
      Serial.printf("[EPD] blackBase silent establish: 0x10 black written, no waveform (no flash)\n");
      return;
    }
    const bool useGc = establish || _forceFullClear || _forceGcNext;
    _blackBaseEstablished = true;
    _forceFullClear = false;   // 黑基分支自行消费清屏预约(转 GC), 不落入下方常规分支
    _forceGcNext = false;
    _firstDisplaySinceBoot = false;  // 建立帧即为 GC 全清, 冷启动白清逻辑不再触发
    // [2026-11-07 全局深色模式] 反色切换标志一并消费: 开机 setInverted(true) 会置
    //   _inversionDirty(常规路径据此把首帧 FAST 提升 HALF 保证差分极性一致)。黑基分支的
    //   建立帧/清屏帧本就是 GC 全清(绝对波形, 与差分极性无关), 首帧即对齐, 此处置 false
    //   防止残留导致后续 displayGrayBuffer/displayWindow 等防御分支持续走 fallback。
    _inversionDirty = false;
    // 内容哈希拦截(同 baseless 分支语义): 非清屏帧且画面与上次成功推屏逐字节相同 →
    // 面板已是目标画面, 整帧跳过(不碰控制器, 不闪)。相同内容重刷本不产生新残影。
    if (!useGc && s_blHashMagic == kBlHashMagicValid &&
        s_blContentHash == blFrameHash(frameBuffer, bufferSize)) {
      Serial.printf("[EPD] blackBase skip: framebuffer identical, no flash\n");
      return;
    }
    if (_inverted) invertBytes(frameBuffer, bufferSize);
    // 建立帧传哨兵(驱动识别后 0x10 写全黑常量流, 不解引用指针); 常规帧传 nullptr +
    // _skipOldRamWrite → 驱动跳过 0x10。清屏预约统一消费为 GC(useGc), 普通帧保持调用方
    // 传入的 mode(FAST_REFRESH=DU 差分)。
    _driver->display(_bus, frameBuffer, establish ? kBlackOldRam : nullptr,
                     toInternal(useGc ? FULL_REFRESH : mode), turnOffScreen);
    if (_inverted) invertBytes(frameBuffer, bufferSize);
    _shadowValid = false;  // 阻塞路径已把面板刷成新帧, 异步影子缓存失效
    s_blContentHash = blFrameHash(frameBuffer, bufferSize);
    s_blHashMagic = kBlHashMagicValid;
    return;
  }
  if (!ensurePrevFrameBuffer()) {
    Serial.printf("[EPD] displayBuffer: _prevFb unavailable, degrade to baseless FULL refresh\n");
    // [2026-11-02 修复A] baseless 降级分支原本在 L730 的 _firstDisplaySinceBoot 白底全清逻辑【之前】被绕过:
    //   本分支 L716 直接 return, 早于 L730 的"首屏强制白底全清"。后果(见 EPUB 静默重启 debug): 上电/
    //   静默重启后面板若残留非白图(如 blackFlashBeforeRestart 驱成的黑、或断电保留的休眠壁纸), 首帧用
    //   prev==frameBuffer(内容)推屏 → 白像素 WW 不驱动 → 残影清不掉("黑刷完屏幕没刷干净")。
    //   现补: 首屏强制一次"旧 RAM 写全白 + 白闪"建立干净白底(与 L730 非 baseless 路径同语义), 再清标志。
    //   仅 e39p1 家族(断电保留旧图最严重); 其它面板 armSoftClearNext 空操作, 行为不变。prev=nullptr 让
    //   驱动把旧 RAM 写全白(见 UC8279Driver::display 的 prev==nullptr 分支), 与 _prevFb 全白等价。
    if (_firstDisplaySinceBoot && BoardConfig::isE39P1Family()) {
      _firstDisplaySinceBoot = false;
      // [2026-11-06 首屏白闪→黑刷] 原 armSoftClearNext() 白闪(LUT_SOFT)建立干净白底(2026-10-26 白闪
      //   统一策略), 用户指令"所有触发白刷的操作都改成黑刷"后撤销: 不预约, 走默认 LUT_GC 黑闪(~880ms)
      //   完成同样的"旧 RAM 写全白 + 全清"白底建立, 仅过渡形态黑闪。
      _forceGcNext = false;                         // 消费, 避免泄漏到后续刷新
      _forceFullClear = false;
      if (_inverted) invertBytes(frameBuffer, bufferSize);
      // prev=nullptr → 驱动旧 RAM 写全白; 新 RAM=frameBuffer(内容) → 白像素 BW(白→内容白)被驱动、
      // 黑像素 BB(白→内容黑)被驱动, 终态=干净白底+内容, 残影消失。
      _driver->display(_bus, frameBuffer, nullptr, toInternal(FULL_REFRESH), turnOffScreen);
      if (_inverted) invertBytes(frameBuffer, bufferSize);
      _shadowValid = false;                         // 阻塞路径已把面板刷成新帧, 异步影子缓存失效
      // [2026-11-06 内容哈希] 首屏已把面板刷成 frameBuffer: 立即建立哈希基线, 后续
      //   相同内容(如传书页 Connecting 静置)的冗余推屏可整帧跳过。
      s_blContentHash = blFrameHash(frameBuffer, bufferSize);
      s_blHashMagic = kBlHashMagicValid;
      return;
    }
    // [2026-11-06 内容没变化不闪屏] baseless 分支的冗余推屏拦截: 哈希基线有效且
    //   本帧与上次成功推屏逐字节相同、又无任何强制清屏预约(黑刷/全清/白刷)时,
    //   屏上画面已经是目标画面 —— 整帧 return, 不碰控制器, 彻底消除"内容没变也
    //   闪一下"(PhoneTransferActivity 连接静置期每隔几秒闪一次的根因)。
    //   代价: 周期黑刷计数暂停累积(本帧被跳过不计), 残影清理由下一次真实内容
    //   变化的推屏继续承担 —— 相同内容反复刷本就不产生新残影, 无影响。
    if (s_blHashMagic == kBlHashMagicValid && !_forceGcNext && !_forceFullClear &&
        s_blContentHash == blFrameHash(frameBuffer, bufferSize)) {
      Serial.printf("[EPD] baseless skip: framebuffer identical, no flash\n");
      return;
    }
    // [2026-10-23 白刷 v2.1] 本分支原恒走 LUT_GC(黑闪 880ms)。e39p1 统一预约白刷: 降级路径
    // old RAM=frameBuffer=新帧(与正常强制全清传 prev=frameBuffer 同一机制), LUT_SOFT 与 GC
    // 一样把每个像素驱到新帧值(w→b 黑驱相位 v2.1 未动, 终态饱和度不变), 仅过渡形态从黑闪
    // 变为整屏白闪 ~600ms。中心化覆盖所有"无基准"场景(低堆 JUMPING toast、退出失败路径、
    // 静默重启前提示帧等, PhonePush/VRCode/CloudDL/WebServer/阅读器 onExit ~15 处), 无需
    // 逐点改; 其它面板 armSoftClearNext 为空实现 → 行为不变。
    // [2026-10-27 周期黑闪] 默认白刷; 仅当上层 forceFullClearNext()(周期全清/Activity 切换)置
    //   _forceGcNext 时跳过白刷预约 → 驱动走 LUT_GC 默认 = 黑闪全清(重新饱和黑字/残影)。
    //   forceSoftClearNext()(白刷)不置该标志 → 仍走白刷, 黑白两路与 forceFullClear/forceSoft
    //   在非 baseless 路径保持一致。两标志在此统一消费(避免泄漏到后续非 baseless 刷新)。
    if (!_forceGcNext) {
      // [2026-10-31 白刷周期黑闪 / 2026-11-06 全量白→黑] 白刷周期 _whiteFlashPeriod 默认已改 0:
      //   ++_whiteFlashCount > 0 恒真 → 本分支恒走 LUT_GC 黑闪全清, 不再预约白刷(禁白刷)。
      //   例外: EPUB 阅读器显式 setWhiteFlashPeriod(7) 保留阅读期白刷; 传书页显式 setWhiteFlashPeriod(0)
      //   与默认一致(幂等)。白刷机制保留(armSoftClearNext 预约路径原样), 供未来按需恢复。
      if (++_whiteFlashCount > _whiteFlashPeriod) {
        _whiteFlashCount = 0;   // 达到周期: 本次改为黑刷(不 arm 白刷), 并重置计数
      } else {
        _driver->armSoftClearNext();  // 白刷预约(LUT_SOFT) —— 默认 period=0 时不可达
      }
    } else {
      _whiteFlashCount = 0;     // 上层显式黑刷(forceFullClearNext): 重置周期计数, 不重复累积
    }
    _forceGcNext = false;
    _forceFullClear = false;
    // _inverted(全局反色显示)时: 正常路径是 invert 新旧两帧再刷、刷完还原；本降级路径
    // old==new 同一块内存, invert 一次→display→再 invert 还原, 显示语义与正常路径一致。
    if (_inverted) invertBytes(frameBuffer, bufferSize);
    _driver->display(_bus, frameBuffer, frameBuffer, toInternal(FULL_REFRESH), turnOffScreen);
    if (_inverted) invertBytes(frameBuffer, bufferSize);
    _shadowValid = false;  // 阻塞路径已把面板刷成新帧, 异步影子缓存失效
    // [2026-11-06 内容哈希] 推屏成功(此时 frameBuffer 已还原为逻辑态): 记录本帧
    //   哈希, 作为下一次"内容没变不闪屏"比对的基线。
    s_blContentHash = blFrameHash(frameBuffer, bufferSize);
    s_blHashMagic = kBlHashMagicValid;
    return;
  }
  // [2026-11-06 内容哈希 v2] 非 baseless 正常路径推屏成功后【建立】哈希基线(见下方 SINGLE_BUFFER
  //   分支尾部)而非入口作废。原因(实机 log 实证): 电脑传书 onEnter 首帧走本路径(_prevFb 差分 +
  //   firstDisplaySinceBoot 白闪), 紧接着 loop() 释放 _prevFb 进 baseless, 同画面第二次推屏时哈希
  //   无效 → 多余 GC 黑闪一次。差分推屏后面板内容同样 = frameBuffer, 哈希基线同样成立 —— 建立
  //   后, "差分末帧 → 释放进 baseless → 同内容推屏"被正确拦截, 不闪。
  if (_inversionDirty && mode == FAST_REFRESH) {
    mode = HALF_REFRESH;
  }
#ifdef EINK_DISPLAY_SINGLE_BUFFER_MODE
  if (_inverted) { invertBytes(frameBuffer, bufferSize); invertBytes(_prevFb, bufferSize); }
  // [e39p1 家族冷启动白清屏 2026-08-03 确立 / 2026-10-23 扩展到 E39P1_42] e-ink 断电保留上一帧图像；
  //   若上次停在 4gray/异常画面或休眠壁纸, 冷启动/深睡唤醒首屏只做「白→内容」差分会保留那张残图
  //   (e39p1_42 实测: 唤醒回首页后残留部分休眠壁纸)。故首屏强制一次 GC 全清(FULL)建立干净白底,
  //   之后所有刷新走差分 DU(不闪、无余影)。仅上电/深睡唤醒后第一次 displayBuffer 触发一次; normal 操作不再清屏、不闪。
  //   [2026-10-23 修复] 原判定 `isE39P1()` 把 E39P1_42 漏掉(E39P1_42 的 ACTIVE.board == Board::E39P1_42,
  //   isE39P1() 返回 false), 导致 e39p1_42 唤醒首屏不走全清 → 残影。改用 isE39P1Family() 覆盖整个 e39p1 家族。
  RefreshMode effMode = mode;
  if (BoardConfig::isE39P1Family() && _firstDisplaySinceBoot) {
    effMode = FULL_REFRESH;          // 首屏全清 → 干净白底(面板断电保留旧图, 必须一次全清)
    // [2026-11-06 首屏白闪→黑刷] 原 armSoftClearNext() 白闪统一策略(2026-10-26)按用户指令
    //   "所有触发白刷的操作都改成黑刷"撤销: 不预约, 走默认 LUT_GC 黑闪(~880ms)完成同样的
    //   首屏全清建立干净白底, 仅过渡形态白闪→黑闪。armSoftClearNext 仅剩 forceSoftClearNext
    //   facade(main.cpp silentRestartToReader)一处使用。
    _firstDisplaySinceBoot = false;  // 之后不再触发
  }
  // [e39p1 切换纯黑屏 2026-08-06] 若上层调过 clearToBlack()，先显示一块纯黑屏(消费一次)：
  // 暂存当前帧 → 帧缓冲填全黑(0x00) + 差分基准填全白(0xFF) → 所有像素走 BW(白→黑)，
  // 经 LUT_GC 强黑驱动(BW 组 0x8E/0x8A, bit7=1)把整屏驱成纯黑；随后恢复帧内容并把基准置黑，
  // 供下面的 forceFullClearNext / 正常渲染做正确差分。malloc 失败则跳过纯黑、退化为普通渲染。
  if (_forceBlackScreen) {
    _forceBlackScreen = false;
    uint8_t* saved = static_cast<uint8_t*>(malloc(bufferSize));
    if (saved != nullptr) {
      memcpy(saved, frameBuffer, bufferSize);              // 暂存新 Activity 内容
      memset(frameBuffer, 0x00, bufferSize);               // 帧缓冲填全黑
      if (_prevFb) memset(_prevFb, 0xFF, bufferSize);     // 基准填全白 → 所有像素 BW(白→黑)
      _driver->display(_bus, frameBuffer, _prevFb, toInternal(FULL_REFRESH), turnOffScreen);
      memcpy(frameBuffer, saved, bufferSize);              // 恢复新 Activity 内容
      free(saved);
      if (_prevFb) memset(_prevFb, 0x00, bufferSize);      // 基准=黑，与刚显示的纯黑屏一致
      _shadowValid = false;
    }
  }
  // [e39p1 强制全清 2026-08-05] Activity 切换时由 ActivityManager 调 forceFullClearNext() 置位本标志：
  // 把差分基准 _prevFb 清成全白 + 强制 FULL_REFRESH(驱动走 LUT_GC 黑闪强清)。
  // SSD1680 旧RAM=全白 → 每个像素都走「白→新」，黑→黑(BB)也被强驱，根治跨 Activity 残留重影
  // （如「设置返回主页后图书黑底残留设置选项字」）。仅消费一次(闪一下)，末尾 memcpy 把 _prevFb
  // 更新为新帧，后续恢复差分 DU 不闪。非 single-buffer 构建(X3)忽略本分支。
  if (_forceFullClear) {
    effMode = FULL_REFRESH;                        // 强制走 LUT_GC 真·全清
    if (_prevFb) memset(_prevFb, 0xFF, bufferSize);  // 旧RAM=全白 → 黑→黑也被强驱
    _forceFullClear = false;
    _forceGcNext = false;  // [2026-10-27] 一并消费, 避免 baseless 路径遗留标志泄漏到后续刷新
  }
  // [e39p1 差分刷新 2026-08-03] 用「上一帧」(_prevFb) 作为差分基准传给驱动：未变像素
  // (白底) 走 WW 温和相位→不闪；变化像素被驱动→无余影。首帧 _prevFb 为全白，等价干净首绘。
  const uint8_t* prev = _prevFb;
  _driver->display(_bus, frameBuffer, prev, toInternal(effMode), turnOffScreen);
  if (_inverted) { invertBytes(frameBuffer, bufferSize); invertBytes(_prevFb, bufferSize); }
  if (_prevFb) memcpy(_prevFb, frameBuffer, bufferSize);  // 存为下一帧的 prev
  // The blocking path resynced the controller's baseline from the live
  // framebuffer; the async shadow no longer matches what is displayed.
  _shadowValid = false;
  // [2026-11-06 内容哈希 v2] 差分推屏完成(此时 frameBuffer 已还原为逻辑态): 面板当前渲染
  //   结果就是 frameBuffer —— 建立哈希基线。后续若先释放 _prevFb 转 baseless 再推同画面,
  //   baseless 分支的"内容没变不闪屏"据此正确拦截(实机 log: 电脑传书连接中多余黑闪的修复)。
  //   注: forceBlackScreen(纯黑中间帧)/forceFullClear(基准清白)只影响过渡形态, 最终面板
  //   仍被本处 display 刷成 frameBuffer, 哈希语义不受影响。
  s_blContentHash = blFrameHash(frameBuffer, bufferSize);
  s_blHashMagic = kBlHashMagicValid;
#else
  const RefreshMode effMode = resolveReleasedMode(mode);
  uint8_t* const next = frameBuffer;
  const uint8_t* const prev = consumePrevFrameFor(effMode);
  if (_inverted) {
    invertBytes(next, bufferSize);
    invertBytes(const_cast<uint8_t*>(prev), bufferSize);
  }
  _driver->display(_bus, next, prev, toInternal(effMode), turnOffScreen);
  if (_inverted) {
    invertBytes(next, bufferSize);
    invertBytes(const_cast<uint8_t*>(prev), bufferSize);
  }
  swapBuffers();
  // [2026-11-06 内容哈希 v2] dual-buffer 构建: swapBuffers 后 frameBuffer 指向另一块缓冲,
  //   面板内容与 frameBuffer 不再对应 —— 哈希基线作废(保守正确: 下次 baseless 多刷一次)。
  blHashInvalidate();
#endif
  _inversionDirty = false;
  // X4 re-seeds RED from the displayed frame inside display(); X3 has no RED plane.
  if (_panelSel != PanelSel::X3) _redRamSynced = true;
}

void FreeInkDisplay::displayBufferAsync(RefreshMode mode) { displayAsyncImpl(mode, /*turnOffScreen=*/false); }

void FreeInkDisplay::displayAsyncImpl(RefreshMode mode, bool turnOffScreen, bool noShadow) {
  // [e39p1 baseless 全刷模式 2026-09-15] 无基准模式下异步无意义且会 malloc 48KB 影子缓冲,
  //   直接降级到阻塞 displayBuffer()(其内部 ensure 返回 false → baseless FULL_REFRESH 全刷)。
  if (_baselessMode) {
    displayBuffer(mode, turnOffScreen);
    return;
  }
  // [2026-11-06 内容哈希] 非 baseless 异步路径会推屏改写面板内容 → 哈希基线失效。
  //   (上方 baseless 早退走 displayBuffer, 由其内部自行维护基线, 不受影响。)
  blHashInvalidate();
  // Keeping the host framebuffer logical is the core inversion contract.
  // Deferred paths may re-read it after returning or allow the caller to draw
  // immediately, so inverted output takes the safe blocking path.
  if (_inverted || _inversionDirty) {
    displayBuffer(mode, turnOffScreen);
    return;
  }
  // [e39p1 浅字修复 2026-08-06] forceFullClearNext() 置位时，异步刷新也必须走 GC 真·全清：
  // displayWithRefreshCycle 在周期计数器归零时置位本标志，期望下一次刷新(含 Epub 的异步
  // overlapRefresh 路径)重新饱和黑字。异步路径无 _prevFb 清白逻辑，故回退到阻塞
  // displayBuffer(FULL_REFRESH)——它内部会清白 _prevFb + 驱动 LUT_GC。每 N 页仅此一次，
  // 牺牲当页异步重叠对阅读无影响。
  if (_forceFullClear) {
    displayBuffer(FULL_REFRESH, turnOffScreen);
    return;
  }
  // Blocking-fallback drivers finish the refresh inside displayAsync(); marking
  // it pending would make the next BUSY sync spin an edge-detect timeout
  // against an idle panel (X3TwoPhase: 1 s). Take the blocking path outright.
  if (!_driver->supportsAsyncDisplay()) {
    displayBuffer(mode, turnOffScreen);
    return;
  }
  syncPendingAsync();
#ifdef EINK_DISPLAY_SINGLE_BUFFER_MODE
  if (noShadow) {
    // Shadow-free contract: the caller keeps the framebuffer untouched until
    // the refresh completes and rebuilds the differential baseline itself
    // (e.g. the tiled-grayscale cleanup), so controller RAM stays the
    // baseline (prev = nullptr) and no 48 KB shadow is allocated.
    _refreshPending = _driver->displayStart(_bus, frameBuffer, nullptr, toInternal(mode), turnOffScreen);
    _shadowValid = false;
    return;
  }
  // The shadow contract lets the caller redraw the framebuffer immediately —
  // a panel whose displayFinish() re-reads the frame (X3 DTM1 sync) cannot
  // honor that; take the blocking path there. Use the noShadow entry (with its
  // frame-intact contract) or triggerDisplay() for X3 overlap.
  if (_panelSel == PanelSel::X3) {
    displayBuffer(mode, turnOffScreen);
    return;
  }
  if (_asyncShadow == nullptr) {
    _asyncShadow = static_cast<uint8_t*>(malloc(bufferSize));
    _shadowValid = false;
  }
  if (_asyncShadow == nullptr) {  // allocation failed: blocking fallback
    displayBuffer(mode, turnOffScreen);
    return;
  }
  // First async update after boot or a blocking display: the controller's RED
  // plane still holds the displayed frame (single-buffer prev = nullptr path);
  // from then on the shadow supplies the baseline on every update.
  _refreshPending =
      _driver->displayStart(_bus, frameBuffer, _shadowValid ? _asyncShadow : nullptr, toInternal(mode), turnOffScreen);
  memcpy(_asyncShadow, frameBuffer, bufferSize);
  _shadowValid = true;
#else
  (void)noShadow;  // dual-buffer: the secondary buffer is the baseline; no shadow exists
  const RefreshMode effMode = resolveReleasedMode(mode);
  // consumePrevFrameFor may return nullptr post-realloc: the driver then diffs
  // against retained RED and, being async, skips the post-refresh resync — RED
  // simply keeps that baseline until the next update rewrites it.
  _refreshPending =
      _driver->displayStart(_bus, frameBuffer, consumePrevFrameFor(effMode), toInternal(effMode), turnOffScreen);
  swapBuffers();
#endif
}

// ============================================================================
// CrossPoint EInkDisplay compatibility surface
// ============================================================================

void FreeInkDisplay::triggerDisplay(RefreshMode mode, bool turnOffScreen) {
  if (_inverted || _inversionDirty) {
    displayBuffer(mode, turnOffScreen);
    return;
  }
  syncPendingAsync();  // finish any prior split/async refresh before starting another
  blHashInvalidate();  // [2026-11-06 内容哈希] 直接推屏改写面板 → 基线失效
#ifdef EINK_DISPLAY_SINGLE_BUFFER_MODE
  const bool deferred = _driver->displayStart(_bus, frameBuffer, nullptr, toInternal(mode), turnOffScreen);
  _shadowValid = false;
#else
  // Pass frameBufferActive as the previous frame, then swap so the caller draws
  // into the inactive buffer while the just-displayed frame is preserved for the
  // X3 post-waveform DTM1 sync the driver stashed a pointer to.
  const RefreshMode effMode = resolveReleasedMode(mode);
  const bool deferred = _driver->displayStart(_bus, frameBuffer, consumePrevFrameFor(effMode), toInternal(effMode),
                                              turnOffScreen);
  swapBuffers();
#endif
  _refreshPending = deferred;
  // X4 refreshes complete inline in displayStart() and re-seed RED from the
  // displayed frame; X3 has no RED plane. Keep the advisory flag truthful.
  if (_panelSel != PanelSel::X3) _redRamSynced = !deferred;
}

void FreeInkDisplay::triggerDisplayAsync(RefreshMode mode, bool turnOffScreen) {
  if (_panelSel == PanelSel::X3) {
    // X3's triggerDisplay() already returns while the waveform runs;
    // completeDisplay() remains its finish and finishDisplayAsync() a no-op.
    triggerDisplay(mode, turnOffScreen);
    return;
  }
  displayAsyncImpl(mode, turnOffScreen);
  // The waveform is reading RED; until something re-seeds it (the grayscale
  // cleanup that follows in the inline-AA flow, or the next blocking display)
  // it is not a valid post-waveform baseline. In the released-secondary case
  // the driver's async path also skips its post-refresh BW/RED resync.
  _redRamSynced = false;
}

// Compat aliases: one pending state, one finish path (see syncPendingAsync).
void FreeInkDisplay::finishDisplayAsync() { syncPendingAsync(); }

void FreeInkDisplay::completeDisplay() { syncPendingAsync(); }

void FreeInkDisplay::syncRedRamFromFrameBuffer() {
  // X3 has no host-managed previous-frame plane (its baseline lives in DTM1); the
  // advisory flag is meaningless there.
  if (_panelSel == PanelSel::X3) return;
#ifdef EINK_DISPLAY_SINGLE_BUFFER_MODE
  // Single-buffer builds: the driver reseeds RED from the framebuffer after every
  // refresh (displayImpl prev==nullptr path), so RED already holds the on-screen
  // frame — nothing to push.
  _redRamSynced = true;
#else
  // Dual-buffer: a fast refresh writes RED from `prev` only at its START, so between
  // refreshes RED holds the frame BEFORE the one now on the panel. That is fine while
  // paging (the next refresh rewrites RED), but the caller is about to release the
  // secondary buffer and switch to single-buffer fast-diff, where the first
  // prev==nullptr refresh reuses whatever RED currently holds. Push the on-screen frame
  // into RED now so that first diff has the correct baseline — this is the anti-ghost
  // seed the reader does before an indexing/build release. Only the release sites call
  // this; the normal per-page path relies on the driver's own `prev` write, so this adds
  // no per-refresh SPI cost.
  syncPendingAsync();  // never touch RED while a waveform is still reading it
  const uint8_t* onScreen = frameBufferActive ? frameBufferActive : frameBuffer;
  if (onScreen) {
    if (_inverted) invertBytes(const_cast<uint8_t*>(onScreen), bufferSize);
    _driver->seedPreviousFrame(_bus, onScreen);
    if (_inverted) invertBytes(const_cast<uint8_t*>(onScreen), bufferSize);
  }
  _redRamSynced = true;
  // The host just asserted a known baseline; the post-realloc one-shot (if
  // armed) is superseded.
  _redBaselineAuthoritative = false;
#endif
}

// Kept as a stable entry point for firmware already calling it; the logic
// lives in displayAsyncImpl's noShadow path.
void FreeInkDisplay::displayBufferAsyncNoShadow(RefreshMode mode) {
  displayAsyncImpl(mode, /*turnOffScreen=*/false, /*noShadow=*/true);
}

void FreeInkDisplay::displayWindow(uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool turnOffScreen) {
#if defined(SSD1677_PROBE_DEBUG) && SSD1677_PROBE_DEBUG
  Serial.printf("[EPD] displayWindow %u,%u %ux%u\n", x, y, w, h);
#endif
  // [2026-11-10 黑基常开化] 黑基模式下窗口差分的基准语义不成立: 基准应是 _prevFb(退休后恒
  //   null, 传给驱动 prev=null 会写全白 old RAM, 打烂黑台账), 且黑基准在控制器 old RAM 而非
  //   可分区比对的宿主缓冲 —— 整帧回退 displayBuffer 走黑基分支(语句级取标志, #ifdef 不进表达式)。
  bool windowDiffBlocked = (_inverted || _inversionDirty);
#ifdef FLASH_SOFT_DU
  windowDiffBlocked = windowDiffBlocked || _blackBaseMode;
#endif
  if (windowDiffBlocked) {
    // A window diff would need an inverted controller baseline for just the
    // requested region. A full refresh is simpler and keeps every driver
    // correct without a second framebuffer.
    displayBuffer(FAST_REFRESH, turnOffScreen);
    return;
  }
  syncPendingAsync();
  blHashInvalidate();  // [2026-11-06 内容哈希] 窗口差分刷新改写面板局部 → 整帧基线失效
#ifdef EINK_DISPLAY_SINGLE_BUFFER_MODE
  // [e39p1 差分刷新 2026-08-03] 单缓冲用 _prevFb 作为窗口差分基准；刷新后更新基准。
  _driver->displayWindow(_bus, frameBuffer, _prevFb, x, y, w, h, turnOffScreen);
  if (_prevFb) memcpy(_prevFb, frameBuffer, bufferSize);
  _shadowValid = false;
#else
  _driver->displayWindow(_bus, frameBuffer, frameBufferActive, x, y, w, h, turnOffScreen);
#endif
}

void FreeInkDisplay::displayGrayBuffer(bool turnOffScreen, const unsigned char* lut, bool factoryMode) {
#if defined(SSD1677_PROBE_DEBUG) && SSD1677_PROBE_DEBUG
  Serial.printf("[EPD] displayGrayBuffer\n");
#endif
  // Inverted mode deliberately renders a crisp BW page. Writing normal
  // grayscale planes afterward would partially undo the output inversion.
  if (_inverted) return;
#ifdef FLASH_SOFT_DU
  // [2026-11-10 黑基常开化] 灰度推屏把控制器 0x10/0x13 当 LSB/MSB 灰度平面写 → 黑基准(0x10 恒黑)
  //   被灰度数据覆盖。复位建立标志, 让下一个 BW 帧走建立帧重建黑基准 —— 否则后续帧拿灰度残数据
  //   当黑台账做差分, 全屏错驱。消费点: SleepActivity 壁纸 / XTC·EPUB 书内封面灰度 / ReaderUtils。
  if (_blackBaseMode) _blackBaseEstablished = false;
#endif
  syncPendingAsync();
  _shadowValid = false;
  _redRamSynced = false;  // grayscale leaves RED holding a gray plane, not the BW baseline
  blHashInvalidate();     // [2026-11-06 内容哈希] 灰度推屏改写面板(屏上≠frameBuffer 的 BW 态) → 基线失效
  _driver->displayGray(_bus, frameBuffer, turnOffScreen, lut, factoryMode);
}

void FreeInkDisplay::refreshDisplay(RefreshMode mode, bool turnOffScreen) { displayBuffer(mode, turnOffScreen); }

void FreeInkDisplay::copyGrayscaleBuffers(const uint8_t* lsbBuffer, const uint8_t* msbBuffer) {
  if (_inverted) return;
  syncPendingAsync();  // RAM writes must not race a deferred refresh
  _driver->copyGrayscaleLsb(_bus, lsbBuffer);
  _driver->copyGrayscaleMsb(_bus, msbBuffer);
}

void FreeInkDisplay::displayGrayscaleBase(RefreshMode fallback, bool turnOffScreen) {
  if (_inverted || _inversionDirty) {
    displayBuffer(fallback, turnOffScreen);
    return;
  }
  syncPendingAsync();
  _shadowValid = false;
  _driver->displayGrayscaleBase(_bus, frameBuffer, toInternal(fallback), turnOffScreen);
}

void FreeInkDisplay::preconditionGrayscale() {
  if (_inverted) return;
  syncPendingAsync();
  _driver->preconditionGrayscale(_bus, 0, 0, getDisplayWidth(), getDisplayHeight());
}

void FreeInkDisplay::preconditionGrayscale(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
  if (_inverted) return;
  syncPendingAsync();
  _driver->preconditionGrayscale(_bus, x, y, w, h);
}

void FreeInkDisplay::copyGrayscaleLsbBuffers(const uint8_t* lsbBuffer) {
  if (_inverted) return;
  syncPendingAsync();
  _driver->copyGrayscaleLsb(_bus, lsbBuffer);
}

void FreeInkDisplay::copyGrayscaleMsbBuffers(const uint8_t* msbBuffer) {
  if (_inverted) return;
  syncPendingAsync();
  _driver->copyGrayscaleMsb(_bus, msbBuffer);
}

void FreeInkDisplay::writeGrayscalePlaneStrip(GrayPlane plane, const uint8_t* rows, uint16_t yStart,
                                              uint16_t numRows) {
  if (_inverted) return;
  syncPendingAsync();  // no-op in the reader flow (it waits first); guards misuse
  _driver->writeGrayscalePlaneStrip(_bus, plane == GRAY_PLANE_LSB ? freeink::GrayPlane::Lsb : freeink::GrayPlane::Msb,
                                    rows, yStart, numRows);
}

bool FreeInkDisplay::supportsStripGrayscale() const {
  return !_inverted && _driver && _driver->supportsStripGrayscale();
}

bool FreeInkDisplay::supportsGrayscale() const {
  return !_inverted && _driver && _driver->supportsGrayscale();
}

void FreeInkDisplay::cleanupGrayscaleBuffers(const uint8_t* bwBuffer) {
  syncPendingAsync();
  if (!_inverted) {
    _driver->cleanupGrayscaleBuffers(_bus, bwBuffer);
  }
  // Restore frameBuffer so subsequent BW draws paint onto a valid BW baseline
  // rather than the stale LSB/MSB grayscale plane data that was there before.
  if (frameBuffer && bwBuffer && frameBuffer != bwBuffer)
    memcpy(frameBuffer, bwBuffer, bufferSize);
}
#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
void FreeInkDisplay::cleanupGrayscaleWithPreviousBuffer() {
  const uint8_t* baseline = frameBufferActive ? frameBufferActive : frameBuffer;
  if (!_inverted) {
    _driver->cleanupGrayscaleBuffers(_bus, baseline);
  }
  if (frameBuffer && baseline && frameBuffer != baseline)
    memcpy(frameBuffer, baseline, bufferSize);
}
#endif

void FreeInkDisplay::requestResync(uint8_t settlePasses) {
  if (_driver) _driver->requestResync(settlePasses);
}

void FreeInkDisplay::skipInitialResync() {
  if (_driver) _driver->skipInitialResync();
}

void FreeInkDisplay::requestCompleteWaveformNextRefresh() {
  if (_driver) _driver->requestCompleteWaveformNextRefresh();
}

void FreeInkDisplay::setFastRefreshCutoffMs(uint16_t ms) {
  if (_driver) _driver->setFastRefreshCutoffMs(ms);
}

uint16_t FreeInkDisplay::fastRefreshCutoffMs() const {
  return _driver ? _driver->fastRefreshCutoffMs() : 0;
}

void FreeInkDisplay::grayscaleRevert() {
  if (!_inverted && _driver) _driver->grayscaleRevert(_bus, frameBuffer);
}

void FreeInkDisplay::setCustomLUT(bool enabled, const unsigned char* lutData) {
  if (_driver) _driver->setCustomLut(_bus, enabled, lutData);
}

void FreeInkDisplay::deepSleep() {
  // [2026-11-09 黑基准 RST 跟踪] 深睡(0x07/0xA5)本身不损 RAM, 但下一次推屏必走
  //   "0x07 退睡 + RST + sendConfig"全量唤醒(Uc8279Driver.cpp:698-709) → 提前置位,
  //   黑基分支在下一次推屏前转建立帧重建 0x10 黑基准(screenPowerOff 空闲断屏路径)。
  //   [2026-11-10] 仅黑基编译开关下置位(同 begin(), 唯一消费点 = 黑基分支)。
#ifdef FLASH_SOFT_DU
  _panelResetPending = true;
#endif
  syncPendingAsync();
  if (_driver) _driver->deepSleep(_bus);
}

// ============================================================================
// Desktop/test helper
// ============================================================================

void FreeInkDisplay::saveFrameBufferAsPBM(const char* filename) {
#ifndef ARDUINO
  const uint8_t* buffer = getFrameBuffer();
  std::ofstream file(filename, std::ios::binary);
  if (!file) return;

  // Rotate 90 degrees counterclockwise: 800x480 landscape -> 480x800 portrait.
  const int W = DISPLAY_WIDTH;
  const int H = DISPLAY_HEIGHT;
  const int WB = W / 8;

  file << "P4\n" << H << " " << W << "\n";
  std::vector<uint8_t> rotated((H / 8) * W, 0);
  for (int outY = 0; outY < W; outY++) {
    for (int outX = 0; outX < H; outX++) {
      const int inX = outY;
      const int inY = H - 1 - outX;
      const int inByte = inY * WB + (inX / 8);
      const int inBit = 7 - (inX % 8);
      const bool isWhite = (buffer[inByte] >> inBit) & 1;
      if (!isWhite) {
        const int outByte = outY * (H / 8) + (outX / 8);
        const int outBit = 7 - (outX % 8);
        rotated[outByte] |= (1 << outBit);
      }
    }
  }
  file.write(reinterpret_cast<const char*>(rotated.data()), rotated.size());
#else
  (void)filename;
#endif
}

}  // namespace freeink
