#pragma once

// SSD1680_42 panel driver — E39P1 板型 + 4.2" SE0450NQW03 屏 (800x480 B/W)。
//
// 【定位】这是 e39p1 板型上「4.2 寸屏」的独立驱动，与 3.98" 屏的 UC8279Driver
//   完全解耦：两个驱动文件互不 include、互不调用、registry 里由不同
//   FREEINK_DRIVER_* 宏选链。原 UC8279Driver.cpp（SSD1680/3.98"）一字未改。
//
// 【命令集来源】SS0450NQW03-MNG-A0 参考驱动（SE0450NQW03-MNG-A0_参考代码_V0.1.txt），
//   属于 SSD16xx / UC8xxx 同族控制器。与 3.98" NZ12 的差异点（本驱动据此实现）：
//     * 分辨率经 0x61 TRES + 0x65 设定（参考源=800 / gate=480），而非 0x91/0x90 扫描表；
//     * 刷新触发 = 0x17 + 0xA5（3.98" 走 0x12）；
//     * 0x82 VCOM = 0x2A（3.98" 用 0x3A）；
//     * LUT 每组仅 42 字节（参考 5 组×42），与 UC8279Driver 现有 LUT 前 42 字节逐字节一致；
//     * 0x50 CDI/VCOM = 0xD7（GC/DU 共用，参考固定值）。
//   两者共用的：PSR 0x3F/0x4A、0x01(0x43...)、0x06、0x30(0x0F)、0xE1(0x02)、
//   电源模型（BKLT=GPIO12 panel power-enable，刷新时才上电、帧间断电）。
//
// 【纯 B/W】4.2" 参考驱动无 4 灰阶，本驱动只实现 B/W 路径；supportsGrayscale() 取基类默认
//   false（profile 的 enable4Gray 亦为 false），阅读器自动跳过灰度 pass。
//
// 【结构体 / 类】 本文件引入的头文件及其提供的【宏 / 类型 / 函数】：
//   BoardConfig.h  -> BoardConfig 命名空间、BoardProfile、DisplayController、isE39P1 等
//                     （仅用于读取 ACTIVE profile 的引脚/分辨率/电源使能脚，不含屏幕逻辑分支）
//   PanelDriver.h  -> PanelDriver 抽象基类（spiHz/busyPolarity/geometry/begin/display/... 虚接口）
//                     + RefreshMode / GrayPlane / PanelGeometry 类型
//   EpdBus.h      -> EpdBus 类（cmd/data/waitBusy/waitRefreshComplete/reset/引脚访问等 SPI 封装）

#include <BoardConfig.h>
#include "PanelDriver.h"

namespace freeink {

class SSD1680_42Driver : public PanelDriver {
 public:
  SSD1680_42Driver();

  // ── 总线配置（facade 在 begin() 前读取）──
  uint32_t spiHz() const override;
  BusyPolarity busyPolarity() const override { return BusyPolarity::ActiveLow; }  // 4.2" BUSY 低有效
  // 4.2" 参考固件未明说 SPI mode；沿用 e39p1 板型实测的 mode 3（CPOL=1/CPHA=1），与 UC8279Driver 一致。
  uint8_t spiMode() const override { return 3; }
  PanelGeometry geometry() const override;

  // ── 生命周期 ──
  void begin(EpdBus& bus) override;
  void deepSleep(EpdBus& bus) override;

  // ── 核心刷屏（载 RAM + 刷新）──
  // 【作用】把帧缓冲 fb 推到面板并显示。prev 在本驱动恒为 nullptr（单缓冲），旧 RAM 写全白。
  // 【入参】fb=新帧(1bpp, 字节对齐, 行序与 UC8279Driver 一致：物理行 row 对应 fb 行 _h-1-row)；
  //         prev=B/W 差分基准（本驱动忽略，始终写全白旧 RAM）；mode=FULL/HALF 走 GC 强清、FAST 走 DU 差分；
  //         turnOff=刷新后是否断电（本驱动恒断电，忽略）。
  // 【返回值】void；刷新在内部 waitRefreshComplete 等待完成。
  void display(EpdBus& bus, const uint8_t* fb, const uint8_t* prev, RefreshMode mode, bool turnOff) override;

  // 【作用】窗口化 DU 局部刷新（override 基类默认"整屏 DU 快刷"）：只在 fb 的 [x/8,(x+w-1)/8] 列带
  //         重驱，用于选中行高亮等场景，避免整屏白闪。Y 窗口保持控制器默认全高。
  // 【入参】x,y,w,h=fb 像素坐标（y/h 恒被忽略，仅支持全高列带）；其余同 display()。
  void displayWindow(EpdBus& bus, const uint8_t* fb, const uint8_t* prev, uint16_t x, uint16_t y, uint16_t w,
                    uint16_t h, bool turnOff) override;

  // 【作用】[2026-11-17] 覆写基类钩子：控制 prev==nullptr 时控制器 old RAM(0x10) 的写入策略，
  //   与 Uc8279Driver 的黑基准差分语义对齐。上层 setBlackBaseMode(true)（EPUB/图片/传书/扫码等
  //   isE39P1Family 含 4.2"）会置本标志 true。
  //   false(默认): prev==nullptr → old RAM 写全白(常规 baseless 语义)；
  //   true(黑基常驻): 建立帧经哨兵把 0x10 写全黑后，后续 prev==nullptr 帧【跳过】0x10 写入，
  //     控制器 old RAM 保持全黑，DU 用 LUT_DU_42_BLACKBASE(黑驱加强)对比"黑 old vs 新帧" →
  //     黑底像素不驱动(无白闪)、文字正常翻转、旧内容被 BB 组黑驱清掉(无残影)。
  //   ⚠️ 与哨兵识别(防崩溃)是两件事：仅哨兵不 skip 时黑基准只活一帧，下一帧写白即失效 → 残影。
  // 【入参】skip —— true=跳过 old RAM 写入(黑基常驻)；false=恢复默认(prev==nullptr 写全白)。
  // 【返回值】void。
  void setSkipOldRamWrite(bool skip) override { _skipOldRamWrite = skip; }

 private:
  void powerOn(EpdBus& bus);    // 断言 BKLT（面板逻辑上电），上电后 delay(50)
  void powerOff(EpdBus& bus);   // 撤销 BKLT（面板断电，双稳态保留图像）
  void sendConfig(EpdBus& bus); // 寄存器初始化（0x00 PSR → 0x61 TRES → 0x65 → 0x01 → 0x06 → 0x82 → 0x30 → 0xE1）
  void loadLut(EpdBus& bus, const uint8_t* lut, uint8_t vcom);  // 写 0x50 CDI + 0x20..0x24 LUT（每组 42 字节）
  void writeFrame(EpdBus& bus, const uint8_t* fb);    // 0x13 新 RAM：行序反转(物理行= fb 行 _h-1-row)
  void writeOldFrame(EpdBus& bus, const uint8_t* prev); // 0x10 旧 RAM：行序同 writeFrame（本驱动传全白）

  uint16_t _w;
  uint16_t _h;
  uint16_t _wb;          // widthBytes = _w / 8
  uint32_t _bufferSize;  // = _wb * _h
  bool _screenOn = false;
  // [2026-11-17] 黑基准差分：prev==nullptr 时是否跳过 old RAM(0x10) 写入（见 setSkipOldRamWrite）。
  //   false=默认(写全白)；true=黑基常驻(0x10 恒黑，建立帧经哨兵写一次)。1 字节，DRAM 零增量。
  bool _skipOldRamWrite = false;
};

// 单例访问器（Meyers，零堆分配）。仅 FREEINK_DRIVER_SSD1680_42 构建引用它（见 FreeInkDisplay::selectDriver）。
PanelDriver& ssd1680_42Driver();

}  // namespace freeink
