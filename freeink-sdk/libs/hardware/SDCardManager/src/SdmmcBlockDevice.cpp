#include "SdmmcBlockDevice.h"

#if FREEINK_SD_SDMMC

#include <Arduino.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"

#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"

namespace freeink {

// Persistent MSC/DMA bounce buffer size. Matches CFG_TUD_MSC_BUFSIZE (4096), the
// largest single read10/write10 chunk TinyUSB hands our MSC callback, so one
// bounce covers every transfer without looping.
constexpr size_t kSdDmaBounceBytes = 4096;

bool SdmmcBlockDevice::begin(const BoardConfig::SdmmcPins& pins) {
  if (pins.busWidth == 0) return false;

  // Host config matches the OEM (recovered from app1's mountSD via Ghidra): full
  // default capability flags (0x37) with the actual width selected via slot.width
  // only, and the data clock at 40 MHz. The read timeouts we chased earlier were a
  // mount-sequencing problem, not a clock-margin one — see the retry loop below.
  sdmmc_host_t host = SDMMC_HOST_DEFAULT();
  // e39p1 的 SDMMC 总线是 4-bit、经 ESP32-S3 GPIO matrix 走线，在默认 40 MHz 下裕量不足：
  // 卡能挂载（重试循环里 sector 0 单扇区读能成功），但真实文件读写（vol().exists/remove/open
  // 会连续读目录/FAT 扇区）会读超时，报 0x107(ESP_ERR_TIMEOUT)。把 e39p1 单独降到 20 MHz
  // （20000 kHz = SDMMC_FREQ_20M）即稳定；其它板子保持 SDMMC_FREQ_DEFAULT 不变。
  host.max_freq_khz =
      (BoardConfig::ACTIVE.board == BoardConfig::Board::E39P1 ||
       BoardConfig::ACTIVE.board == BoardConfig::Board::E39P1_42) ? 20000 : SDMMC_FREQ_DEFAULT;

  // Slot pin map. The ESP32-S3 routes SDMMC through the GPIO matrix, so the data
  // and clock/command lines are assignable (unlike the classic ESP32's fixed slot).
  sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
  slot.width = pins.busWidth;
  slot.clk = static_cast<gpio_num_t>(pins.clk);
  slot.cmd = static_cast<gpio_num_t>(pins.cmd);
  slot.d0 = static_cast<gpio_num_t>(pins.d0);
  slot.d1 = static_cast<gpio_num_t>(pins.d1);
  slot.d2 = static_cast<gpio_num_t>(pins.d2);
  slot.d3 = static_cast<gpio_num_t>(pins.d3);
  slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

  // [2026-10-09] 移除 2026-10-08 加的「CMD/DAT 五线主动拉高 500ms 再交还 host」时序:
  //   实测卡上电后需 ~187s 才应答 ACMD41, 这 500ms 主动拉高纯属白等(本机 attempt 1 仍 0x107),
  //   故直接进下方 retry 循环 —— 1 轮失败(~3.8s)即放行; 真正挂载交给
  //   HomeActivity::pollSdCardInBackground() / Activity::requireSdCard() 后台补挂(卡就绪后 ~50ms 挂上)。

  // ==========================================================================
  // 开机轮询重试 —— 每一轮都是「deinit → 完整重新挂载」
  //   【背景】旧实现是"同一个 host 原地重复 sdmmc_card_init()": host/slot 一直活着,
  //           卡一旦楔死(工厂 main/board/v2/storage.cpp:55-58 注释: 0x107 = 卡楔死)
  //           就再也救不回来; 而且原地重复 card_init 不会复位 SDMMC 外设。
  //   【做法】任一步失败 → sdmmc_host_deinit() 把 host+slot 整个拆掉, 下一轮重新
  //           sdmmc_host_init() + sdmmc_host_init_slot() + card_init + sector0 真实读。
  //   【依据】sdmmc_host_deinit() → sdmmc_host_deinit_internal() 会把 intr_handle 置
  //           NULL(sdmmc_host.c:845-848); 而 sdmmc_host_init() 只在 intr_handle==NULL
  //           时才走完整初始化, 否则打 "already initialized, skipping init flow" 直接
  //           返回(sdmmc_host.c:498-501)。所以不 deinit 的话, 所谓"重新 init"是假的。
  //   【参数】kMaxAttempts = 1 : 单次 begin() 内部只试 1 轮就返回。
  //           为什么是 1: 一轮失败要花 ~3s(卡没应答时 ACMD41 的命令超时/重试循环),
  //           把多轮重试放在 begin() 内部会把开机流程堵到 7s 以上。改成 1 之后:
  //             - 开机(setup 的 Storage.begin)只试 1 轮 ≈ 3.8s 就放行, 首页照常显示;
  //             - 剩下的重试交给 HomeActivity::pollSdCardInBackground()(每 500ms 一次,
  //               最多 5 次)与 Activity::requireSdCard()(用户点 SD 入口时的按需挂载),
  //               这时"卡已经自己好了", 实测挂载只要 ~50ms。
  //           kRetryDelayMs = 500 : 轮次间隔(保留, kMaxAttempts>1 时生效)。
  //   【注意】挂载成功时必须保持 host 活着, 绝不能 deinit。
  // ==========================================================================
  auto* card = static_cast<sdmmc_card_t*>(malloc(sizeof(sdmmc_card_t)));
  if (!card) return false;
  // SD power/enable pin (sd.powerEnable, GPIO5 on X4 Pro). The OEM mountSD pulses it
  // HIGH→LOW before each attempt and runs the card with the pin held LOW; it is an
  // active-LOW enable that gates the card's data path, not a one-shot rail. Confirmed
  // on hardware: pulsing then holding LOW mounts reliably, whereas driving it HIGH
  // after init breaks every block read with 0x107.
  const int8_t sdPwr = BoardConfig::ACTIVE.sd.powerEnable;
  if (sdPwr >= 0) {
    gpio_hold_dis(static_cast<gpio_num_t>(sdPwr));
    pinMode(sdPwr, OUTPUT);
  }
  // DMA-capable bounce buffer for the sector-0 validation read. SdFat's own cache may
  // live in PSRAM / at an unaligned address; a known-good internal-RAM buffer proves
  // the data path on its own terms.
  auto* probe = static_cast<uint8_t*>(heap_caps_malloc(512, MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
  if (!probe) {
    free(card);
    return false;
  }

  const int kMaxAttempts = 1;           // 单次 begin() 只试 1 轮, 重试交给上层(见上方注释)
  const uint32_t kPollWindowMs = 5000;  // 兜底窗口: kMaxAttempts 调大时限制单轮总时长
  const uint32_t kRetryDelayMs = 500;   // 每轮之间间隔 500ms
  const uint32_t pollStart = millis();  // 作用: 用"减法"判超时, 规避 millis() 回绕

  esp_err_t mountErr = ESP_FAIL;
  int attempt = 0;

  while (true) {
    attempt++;
    // 作用: 清掉上一轮残留的 CSD, 保证下面 capacity==0 只反映"本轮没读到 CSD"
    memset(card, 0, sizeof(*card));

    if (sdPwr >= 0) {
      digitalWrite(sdPwr, HIGH);
      delay(80);
      digitalWrite(sdPwr, LOW);  // run with the enable held LOW
      delay(120);
    }

    // ① host init —— 作用: 开总线时钟 / 复位 SDMMC 外设 / 分配中断与事件队列
    const char* stage = "host_init";
    mountErr = sdmmc_host_init();

    // ② slot init —— 作用: 认领 clk/cmd/d0-d3 引脚, 配 GPIO matrix + 内部上拉, 卡时钟降到 400kHz 探测档
    if (mountErr == ESP_OK) {
      stage = "slot_init";
      mountErr = sdmmc_host_init_slot(host.slot, &slot);
    }

    // ③ card init —— 作用: CMD0/CMD8/ACMD41 把卡从 idle 拉到 ready, 读出 CSD/CID
    esp_err_t initErr = ESP_FAIL;
    if (mountErr == ESP_OK) {
      stage = "card_init";
      initErr = sdmmc_card_init(&host, card);
      if (initErr != ESP_OK && card->csd.capacity == 0) {
        mountErr = initErr;  // CSD 都没读出来, 没有可验证的块, 直接进下一轮
      } else {
        // ④ sector0 真实读 —— 作用: 证明"容量已知"之外数据通路也真通, 通了才算挂上
        stage = "read_sector0";
        mountErr = sdmmc_read_sectors(card, probe, 0, 1);
      }
    }

    if (mountErr == ESP_OK) break;  // 挂载成功: host 必须保持活着, 绝不能 deinit

    // 失败 → 把 host+slot 整个拆掉, 下一轮 sdmmc_host_init() 才是真重新初始化
    sdmmc_host_deinit();  // 作用: 释放中断/队列并把 intr_handle 置 NULL(sdmmc_host.c:845-848)

    if (Serial)
      Serial.printf("[%lu] [SD] attempt %d failed at %s: err=%s (card_init=%s); full re-init in %u ms\n",
                    millis(), attempt, stage, esp_err_to_name(mountErr),
                    esp_err_to_name(initErr), (unsigned)kRetryDelayMs);

    // 轮次用尽 —— 剩下来的重试交给上层(Home 后台轮询 / requireSdCard 按需挂载)
    if (attempt >= kMaxAttempts) break;
    if (millis() - pollStart >= kPollWindowMs) break;  // 兜底窗口, 同样只是判死而非继续等
    delay(kRetryDelayMs);
  }

  heap_caps_free(probe);

  if (mountErr != ESP_OK) {
    if (Serial)
      Serial.printf("[%lu] [SD] SDMMC mount failed after %d attempts / %u ms poll: %s\n",
                    millis(), attempt, (unsigned)kPollWindowMs, esp_err_to_name(mountErr));
    free(card);
    return false;  // 上一轮失败时已经 deinit 过, 这里不用再拆
  }
  _card = card;
  // Allocate the persistent DMA bounce buffer once (see header note). If the
  // allocation fails we degrade to a per-call malloc in readSectors/writeSectors
  // — slower, but still functional. Free any prior buffer first so a re-begin()
  // without end() can't leak.
  if (_bounce) {
    heap_caps_free(_bounce);
    _bounce = nullptr;
    _bounceCap = 0;
  }
  _bounce = static_cast<uint8_t*>(heap_caps_malloc(kSdDmaBounceBytes, MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
  _bounceCap = _bounce ? kSdDmaBounceBytes : 0;
  return true;
}

void SdmmcBlockDevice::end() {
  if (_card) {
    free(_card);
    _card = nullptr;
    sdmmc_host_deinit();
  }
  if (_bounce) {
    heap_caps_free(_bounce);
    _bounce = nullptr;
    _bounceCap = 0;
  }
}

// esp-idf SDMMC uses DMA, which requires the transfer buffer to be in DMA-capable
// internal RAM and word-aligned. SdFat's cache buffers aren't guaranteed to be
// (PSRAM / arbitrary alignment), which makes sdmmc_read/write_sectors fail. Bounce
// through a DMA-capable buffer. (heap_caps_aligned_alloc via MALLOC_CAP_DMA.)
bool SdmmcBlockDevice::readSectors(Sector_t sector, uint8_t* dst, size_t ns) {
  if (!_card) return false;
  const size_t bytes = ns * 512u;
  // Reuse the persistent DMA bounce buffer when it fits; only fall back to a
  // one-shot malloc for an unexpectedly large request (shouldn't happen — the
  // MSC path caps each callback at CFG_TUD_MSC_BUFSIZE = 4096 bytes, and SdFat
  // reads in 512 B / 1 KB cache blocks). SD is accessed serially here: in MSC
  // mode the FAT volume is unmounted (suspendForUsb), and in file mode only the
  // app task touches the card, so the shared buffer needs no lock.
  uint8_t* bounce = _bounce;
  bool owned = false;
  if (!bounce || bytes > _bounceCap) {
    bounce = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
    if (!bounce) return false;
    owned = true;
  }
  const esp_err_t e = sdmmc_read_sectors(static_cast<sdmmc_card_t*>(_card), bounce, sector, ns);
  if (e == ESP_OK) memcpy(dst, bounce, bytes);
  if (owned) heap_caps_free(bounce);
  return e == ESP_OK;
}

bool SdmmcBlockDevice::writeSectors(Sector_t sector, const uint8_t* src, size_t ns) {
  if (!_card) return false;
  const size_t bytes = ns * 512u;
  uint8_t* bounce = _bounce;
  bool owned = false;
  if (!bounce || bytes > _bounceCap) {
    bounce = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
    if (!bounce) return false;
    owned = true;
  }
  memcpy(bounce, src, bytes);
  const esp_err_t e = sdmmc_write_sectors(static_cast<sdmmc_card_t*>(_card), bounce, sector, ns);
  if (owned) heap_caps_free(bounce);
  return e == ESP_OK;
}

Sector_t SdmmcBlockDevice::sectorCount() {
  return _card ? static_cast<Sector_t>(static_cast<sdmmc_card_t*>(_card)->csd.capacity) : 0;
}

}  // namespace freeink

#endif  // FREEINK_SD_SDMMC
