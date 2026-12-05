#include "SSD1680_42Driver.h"

#include <Arduino.h>  // Serial (mirror debug log)
#include <BoardConfig.h>
#include <string.h>  // memset（清旧 RAM 用）

namespace freeink {
namespace {

// ============================================================================
// LUT 波形（4.2" SE0450NQW03 参考驱动，每组 42 字节 = 6 行 × 7）
//   来源：SE0450NQW03-MNG-A0_参考代码_V0.1.txt 的 lut_R20..R24_GC / _DU。
//   与 UC8279Driver.cpp 现有 LUT_GC/LUT_DU 的【前 42 字节逐字节一致】——
//   参考驱动循环只写 42 字节（跳过每组的第 7 行全零填充），故本驱动定长 42 字节/组，
//   不溢出 4.2" 控制器 LUT RAM（若按 3.98" 的 49 字节写会把尾随 0 写进非法区间）。
//   GC = Global Clear（强清，FULL/HALF 用）；DU = Differential Update（差分，FAST 用）。
// ============================================================================

// GC — Global Clear
static const uint8_t LUT_GC_42[] = {
    /*R20 Vcom*/ 0x01, 0x18, 0x04, 0x0E, 0x0A, 0x01, 0x01,
                  0x01, 0x0A, 0x00, 0x00, 0x00, 0x01, 0x01,
                  0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*R21 WW*/   0x01, 0x58, 0x04, 0x8E, 0x8A, 0x01, 0x01,
                  0x01, 0x0A, 0x00, 0x00, 0x00, 0x01, 0x01,
                  0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*R22 BW*/   0x01, 0x18, 0x04, 0x8E, 0x8A, 0x01, 0x01,
                  0x01, 0x0A, 0x00, 0x00, 0x00, 0x01, 0x01,
                  0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*R23 WB*/   0x01, 0x18, 0x04, 0x4E, 0x0A, 0x01, 0x01,
                  0x01, 0x4A, 0x00, 0x00, 0x00, 0x01, 0x01,
                  0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*R24 BB*/   0x01, 0x98, 0x04, 0x4E, 0x0A, 0x01, 0x01,
                  0x01, 0x4A, 0x00, 0x00, 0x00, 0x01, 0x01,
                  0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

// DU — Differential Update
static const uint8_t LUT_DU_42[] = {
    /*R20 Vcom*/ 0x01, 0x06, 0x01, 0x06, 0x06, 0x01, 0x01,
                  0x01, 0x04, 0x01, 0x01, 0x00, 0x01, 0x01,
                  0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*R21 WW*/   0x01, 0x06, 0x81, 0x06, 0x06, 0x01, 0x01,
                  0x01, 0x04, 0x01, 0x01, 0x00, 0x01, 0x01,
                  0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*R22 BW*/   0x01, 0x86, 0x81, 0x86, 0x86, 0x01, 0x01,
                  0x01, 0x84, 0x81, 0x01, 0x00, 0x01, 0x01,
                  0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*R23 WB*/   0x01, 0x46, 0x41, 0x46, 0x46, 0x01, 0x01,
                  0x01, 0x44, 0x41, 0x01, 0x00, 0x01, 0x01,
                  0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*R24 BB*/   0x01, 0x06, 0x01, 0x06, 0x06, 0x01, 0x01,
                  0x01, 0x04, 0x01, 0x41, 0x00, 0x01, 0x01,
                  0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

// [2026-11-17 黑基残影修复] LUT_DU_42_BLACKBASE —— 黑基准差分模式专用 DU 表，与 LUT_DU_42
//   唯一差异 = BB 组两行；其余 Vcom/WW/BW/WB 四组逐字节照抄，极性位(bit7-6)全部厂商原值不动。
//   为何要改: 黑基常驻下控制器 old RAM(0x10) 恒黑，"新帧要黑"的像素(黑底上要显示的字)全部走
//   BB 组对比；原 DU_42 的 BB 组黑驱仅 1 帧(row1 B3=0x41, 极性 01 + 帧数 1) → 物理白的像素
//   被轻推 1 帧只到深灰 → 新字偏浅 + 上一页内容驱不净 → 残影(UC8279 2026-11-09 同型问题)。
//   改动(镜像 UC8279 LUT_DU_BLACKBASE，仅改 bits5-0 帧数字段，极性位保持):
//     row0: B1/B3/B4 0x06→0x02 (padding 帧数收窄，给黑驱让出帧预算)
//     row1: B1 0x04→0x02, B3 0x41→0x4E (黑驱 1→14 帧, 极性 01 = BB 厂商原值不动), B4 0x00 保持
//   帧预算: 14 帧黑驱 = GC BB 组(0x4E)同款实证档位；padding 收窄后组总帧不超预算 → 时长不变。
//   [影响面隔离] 仅 _skipOldRamWrite(黑基模式)时选用(见 display() 的 LUT 选择)；常规 DU(TXT
//   阅读器等)仍用 LUT_DU_42，零回归。static const = rodata，DRAM 零新增。
#ifdef FLASH_SOFT_DU
static const uint8_t LUT_DU_42_BLACKBASE[] = {
    /*R20 Vcom —— 与 LUT_DU_42 逐字节相同*/
    0x01, 0x06, 0x01, 0x06, 0x06, 0x01, 0x01,
    0x01, 0x04, 0x01, 0x01, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*R21 WW —— 与 LUT_DU_42 逐字节相同(黑基下 old RAM 恒黑, WW 组不执行)*/
    0x01, 0x06, 0x81, 0x06, 0x06, 0x01, 0x01,
    0x01, 0x04, 0x01, 0x01, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*R22 BW —— 与 LUT_DU_42 逐字节相同(背景黑→白 白驱, 兼职清旧字)*/
    0x01, 0x86, 0x81, 0x86, 0x86, 0x01, 0x01,
    0x01, 0x84, 0x81, 0x01, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*R23 WB —— 与 LUT_DU_42 逐字节相同(黑基下 old RAM 恒黑, WB 组不执行)*/
    0x01, 0x46, 0x41, 0x46, 0x46, 0x01, 0x01,
    0x01, 0x44, 0x41, 0x01, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*R24 BB —— 唯一改动: row0 B1/B3/B4 0x06→0x02, row1 B1 0x04→0x02,
      B3 0x41→0x4E(黑驱 1→14 帧, 极性 01 原值), B4 0x00 保持。*/
    0x01, 0x02, 0x01, 0x02, 0x02, 0x01, 0x01,
    0x01, 0x02, 0x01, 0x4E, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
#endif

constexpr int SSD1680_42_LUT_GROUP = 42;  // 4.2" 参考驱动每组 42 字节（非 3.98" 的 49）
// 【2026-09-03 实机纠正】控制器 gate 总数 = 600（非可见 480）。
//   参考代码两条独立证据：① 扫描方向 1/2 的 0x61 TRES 均写 gate=0x0258(600)；
//   ② 扫描方向 3/4 的 0x90 显示窗口 YS=0x0078(120)..YE=0x0257(599)。
//   gate 驱动移位时钟必须按 600 条打满，可见 480 行只是其中一部分；
//   只设 480 会导致 gate 时序错位 → 整屏残影/叠影/竖带（e39p1_42 实机复现）。
//   帧数据仍只写 480 行（RAM row 0..479, 48000 字节，与参考 EPD_WIDTH*EPD_HEIGHT/8 一致），
//   RAM row 480..599 属边框区，无需写。
constexpr uint16_t SSD1680_42_GATE_TOTAL = 600;

// [2026-10-23 电荷泵卡死恢复] 0x04(POWER ON, 开内部电荷泵高压) 的 BUSY 等待异常阈值。
//   实测正常 30~450ms；个别整机上 booster 软启动失败/卡死时 BUSY 一直为"忙"，等待撞满
//   30s 超时(实机 log: config-0x04 30006ms ×2 + refresh/power-off 各 30010ms)。原实现在
//   超时后【照常】载 LUT、写帧、发 0x17 刷新 —— 电荷泵未就绪/正在爬升时执行波形, 驱动
//   电压不足 → 整屏被刷成"暗灰底+横向条带"花屏(e-ink 双稳态, 刷坏的画面一直驻留)。
//   2s 阈值与正常值隔一个数量级, 且远小于 30s 超时, 触发即代表异常。
constexpr uint32_t kPumpReadyAbnormalMs = 2000;

// [2026-10-23 电荷泵卡死恢复] 面板硬断电重启: GPIO12 拉低断电 → 重新上电 → RST 脉冲。
//   与 powerOff() 不同(2026-10-08 起 GPIO12 刷新后保持 HIGH), 此处是【故障恢复】专用:
//   给 booster/控制器一次真正的冷启动, 化解"软启动卡死"状态(实机重启后 0x04 恢复 30~410ms)。
//   仅使用 EpdBus 公开接口(pins()/reset()), 故放在匿名命名空间; 重配寄存器(sendConfig,
//   非静态成员)由调用方 display() 在重试前自行补发。
void hardPowerCyclePanel(EpdBus& bus) {
  const int8_t pe = bus.pins().powerEnable;
  if (pe >= 0) {
    digitalWrite(pe, LOW);   // 面板断电(电荷泵/控制器全部掉电)
    delay(120);              // 保持掉电, 让面板电源彻底泄放
    digitalWrite(pe, HIGH);  // 重新上电
    delay(50);               // 同 powerOn() 的稳定延时
  }
  bus.reset();               // RST 脉冲, 控制器回到已知初始态
}

// [2026-11-17 黑基哨兵崩溃修复] "old RAM(0x10) 写全黑"指令哨兵，与 Uc8279Driver.h:197 的
//   kBlackOldRamSentinel() 及 FreeInkDisplay.cpp:87 的 kBlackOldRam 同值 (=0x1)。上层黑基建立帧
//   把它作为 prev 传给 display()：它不是真指针，驱动识别后写全黑常量流，绝不解引用。
//   原因：本驱动原先只有 `if (prev != nullptr) writeOldFrame(prev)`，哨兵 0x1 非 null → 被当真
//   指针 → rowPtr = 1 + 479*100 = 0xBB1D → SPI 读非法地址 → LoadProhibited（e39p1_42 扫码连
//   WiFi 时必崩，e39p1/UC8279 因已识别哨兵而正常）。inline 函数形式（reinterpret_cast 不能 constexpr）。
inline const uint8_t* kBlackOldRamSentinel() { return reinterpret_cast<const uint8_t*>(1); }

}  // namespace

SSD1680_42Driver::SSD1680_42Driver()
    : _w(BoardConfig::ACTIVE.displayWidth),
      _h(BoardConfig::ACTIVE.displayHeight),
      _wb(static_cast<uint16_t>(BoardConfig::ACTIVE.displayWidth / 8)),
      _bufferSize(static_cast<uint32_t>(BoardConfig::ACTIVE.displayWidth / 8) *
                  BoardConfig::ACTIVE.displayHeight) {}

uint32_t SSD1680_42Driver::spiHz() const {
  // 作用：返回本驱动 SPI 时钟；profile 未设(0)时回退 10 MHz（与 3.98" 默认值一致）。
  return BoardConfig::ACTIVE.displaySpiHz != 0 ? BoardConfig::ACTIVE.displaySpiHz : 10000000;
}

PanelGeometry SSD1680_42Driver::geometry() const { return {_w, _h, _wb, _bufferSize}; }

void SSD1680_42Driver::powerOn(EpdBus& bus) {
  // 作用：断言 BKLT(GPIO12, panel power-enable, active-high) 给面板逻辑上电；上电后等 50ms 让电荷泵稳定。
  const int8_t pe = bus.pins().powerEnable;
  if (pe >= 0) {
    digitalWrite(pe, HIGH);
    delay(50);  // e39p1 板型在 BKLT 之后等 50ms 再操作寄存器
  }
}

void SSD1680_42Driver::powerOff(EpdBus& bus) {
  // 作用：撤销 BKLT，切断面板逻辑电源；双稳态墨水屏保留最后一帧图像。
  // [2026-10-08 用户指令] GPIO12(屏供电)刷新结束不再拉低: 原 digitalWrite(pe, LOW) 整段注释,
  //   GPIO12 刷新后保持 HIGH(e39p1_42 与 e39p1 行为对齐)。
  const int8_t pe = bus.pins().powerEnable;
  // if (pe >= 0) {
  //   digitalWrite(pe, LOW);
  // }
  (void)pe;  // pe 现仅占位, 避免 -Wunused-variable
}

// 寄存器初始化 —— 移植自 SE0450NQW03 4.2" 参考驱动，与 3.98" NZ12 的差异：
//   * 分辨率经 0x61 TRES + 0x65 设定（source=800 取自 profile；gate 固定 600 条，可见 480 行，
//     见 SSD1680_42_GATE_TOTAL 注释——实机证实 gate 必须打满 600，写 480 会整屏残影）；
//   * 0x82 VCOM = 0x2A（参考固定值，3.98" 用 0x3A）；
//   其余（PSR 0x3F/0x4A、0x01、0x06、0x30、0xE1）与 3.98" 一致。
//   注意：本函数不含 0x04(POWER ON) / 0x50(LUT) / 0x17(刷新)，那些在 display() 里按帧发送。
void SSD1680_42Driver::sendConfig(EpdBus& bus) {
  const bool mirrorX = BoardConfig::ACTIVE.orientation.mirrorX;  // → SHL(bit2): 面板 SOURCE/列 = 屏上左右；false=0=非镜像
  const bool mirrorY = BoardConfig::ACTIVE.orientation.mirrorY;  // → UD (bit3): 面板 GATE/行   = 屏上上下；true 时清 bit3(UD=0)
  const uint8_t kPsr0 = 0x3F;  // byte0: 4.2" 参考固定基础值，从不随方向翻转
  uint8_t kPsr1 = 0x4A;
  if (mirrorX) kPsr1 |= 0x04;    // SHL bit2: 面板 SOURCE(列) 扫描方向 → 屏上左右（=1 则左右镜像）
  if (mirrorY) kPsr1 &= ~0x08;   // UD  bit3: 面板 GATE(行)   扫描方向 → 屏上上下（=0 则上下颠倒）
  bus.cmd(0x00);
  bus.data(kPsr0);
  bus.data(kPsr1);
  // ── MIRROR DEBUG: 打印 PSR 字节 + 方向 + SHL/UD（来自第二字节）──
  Serial.printf("[MIRROR] PSR(0x00)=0x%02X 0x%02X  mirrorX=%d mirrorY=%d  "
                "SHL(byte1.D2)=%d  UD(byte1.D3)=%d  panel=%dx%d\n",
                kPsr0, kPsr1, (int)mirrorX, (int)mirrorY,
                (int)((kPsr1 >> 2) & 1), (int)((kPsr1 >> 3) & 1),
                _w, _h);

  // 0x61 TRES：设置分辨率。source/_w=800 → 0x0320；gate=600 → 0x0258（见 SSD1680_42_GATE_TOTAL 注释）。
  // 【2026-09-03 实机纠正】此前误判参考代码的 0x0258(600) 为"800×600 模板笔误"而写 480，
  //   实机复现整屏残影/叠影。参考代码没错：gate 必须声明 600 条，帧数据仍写 480 行。
  const uint16_t src = _w;
  const uint16_t gat = SSD1680_42_GATE_TOTAL;
  bus.cmd(0x61);
  bus.data((src >> 8) & 0xFF);
  bus.data(src & 0xFF);
  bus.data((gat >> 8) & 0xFF);
  bus.data(gat & 0xFF);
  // 0x65：扫描地址（全 0 = 默认从 0 起扫）
  bus.cmd(0x65);
  bus.data(0x00);
  bus.data(0x00);
  bus.data(0x00);
  bus.data(0x00);

  // 0x01: Power Setting（0x43 = 开启内部 VDG DC-DC，与 3.98" 一致）
  bus.cmd(0x01);
  bus.data(0x43);
  bus.data(0x00);
  bus.data(0x78);
  bus.data(0x78);
  bus.data(0x17);
  // 0x06: Booster Soft Start
  bus.cmd(0x06);
  bus.data(0x25);
  bus.data(0x25);
  bus.data(0x3C);
  // 0x82: VCOM（4.2" 参考固定 0x2A；3.98" 用 0x3A）
  bus.cmd(0x82);
  bus.data(0x2A);
  // 0x30: PLL
  bus.cmd(0x30);
  bus.data(0x0F);
  // 0xE1: Gate Scan
  bus.cmd(0xE1);
  bus.data(0x02);
}

void SSD1680_42Driver::loadLut(EpdBus& bus, const uint8_t* lut, uint8_t vcom) {
  // 作用：写 0x50 CDI/VCOM + 0x20..0x24 共 5 组 LUT 波形。
  // 【入参】lut=波形表(5×42 字节，行优先)；vcom=0x50 数据（4.2" 固定 0xD7）。
  // 每组 42 字节（SSD1680_42_LUT_GROUP），避免按 3.98" 的 49 字节写溢出 4.2" LUT RAM。
  bus.cmd(0x50);
  bus.data(vcom);

  for (int i = 0; i < 5; i++) {
    bus.cmd(static_cast<uint8_t>(0x20 + i));
    for (int j = 0; j < SSD1680_42_LUT_GROUP; j++) {
      bus.data(lut[i * SSD1680_42_LUT_GROUP + j]);
    }
  }
}

void SSD1680_42Driver::writeFrame(EpdBus& bus, const uint8_t* fb) {
  // 作用：把 fb 写进新 RAM(0x13)。行序反转：物理行 row 对应 fb 的第 (_h-1-row) 行，
  //       与 3.98" UC8279Driver 的 writeFrame 保持一致（同一板型/同一 consumer 帧缓冲约定）。
  constexpr uint16_t kChunk = 64;
  bus.cmd(0x13);
  for (int row = static_cast<int>(_h) - 1; row >= 0; --row) {
    const uint8_t* rowPtr = fb + static_cast<uint32_t>(row) * _wb;
    for (uint32_t off = 0; off < _wb; off += kChunk) {
      const uint16_t n = (off + kChunk <= _wb)
                             ? kChunk
                             : static_cast<uint16_t>(_wb - off);
      bus.data(rowPtr + off, n);
    }
  }
}

void SSD1680_42Driver::writeOldFrame(EpdBus& bus, const uint8_t* prev) {
  // 作用：把 prev 写进旧 RAM(0x10)，行序反转同 writeFrame。本驱动 display() 恒传全白，故 prev 实际是全白缓冲。
  constexpr uint16_t kChunk = 64;
  bus.cmd(0x10);
  for (int row = static_cast<int>(_h) - 1; row >= 0; --row) {
    const uint8_t* rowPtr = prev + static_cast<uint32_t>(row) * _wb;
    for (uint32_t off = 0; off < _wb; off += kChunk) {
      const uint16_t n = (off + kChunk <= _wb)
                             ? kChunk
                             : static_cast<uint16_t>(_wb - off);
      bus.data(rowPtr + off, n);
    }
  }
}

void SSD1680_42Driver::begin(EpdBus& bus) {
  // 作用：上电→RST 复位→寄存器初始化→断电（e39p1 板型帧间隔断电模型）。
  bus.reset();        // RST 脉冲（面板已在 EpdBus power-enable 后上电）
  sendConfig(bus);    // 初始化控制器
  powerOff(bus);      // 4.2" 屏在帧间隔保持断电
  _screenOn = false;
}

void SSD1680_42Driver::display(EpdBus& bus, const uint8_t* fb, const uint8_t* prev, RefreshMode mode, bool turnOff) {
  // 作用：完整一帧 B/W 刷新。流程：上电→复位→配置→(旧RAM)→0x04 上高压→LUT→新帧→0x17+0xA5 刷新→0x02 关高压→断电。
  (void)turnOff;

  powerOn(bus);   // ① 断言 BKLT（面板逻辑上电）
  bus.reset();    // ② RST 脉冲
  sendConfig(bus);// ③ 面板寄存器配置（含 0x61 TRES 分辨率）

  const bool useGc = (mode == RefreshMode::Full || mode == RefreshMode::Half);

  // ④ 旧 RAM(0x10) 写入四态分支（对齐 UC8279Driver 黑基准差分，2026-11-17 补齐 4.2" 黑基常驻）：
  //   ① prev == kBlackOldRamSentinel()(=0x1)  → 写全黑常量流（黑基建立帧，绝不解引用该假地址）；
  //   ② prev == nullptr + _skipOldRamWrite     → 跳过 0x10（黑基常驻：old RAM 保持建立帧的全黑）；
  //   ③ prev != nullptr（非哨兵真指针）        → 写上一帧（常规差分，防御性保留）；
  //   ④ prev == nullptr 默认                  → 写全白（本驱动既有 baseless 语义）。
  //   [残影修复] 修复前只有 ①③④，黑基模式的上层每帧传 nullptr → 走④写全白，把①刚建立的黑基准
  //   立刻冲掉 → 黑基只活一帧 → 上一页内容清不掉(残影)。补②后黑基准常驻，配合 LUT_DU_42_BLACKBASE
  //   的黑驱加强，黑底/文字都正确驱动。
  //   复用同一块 64B 静态块做黑/白常量流（两分支互斥），不新增静态数组，DRAM 零增量。
  constexpr uint16_t kChunk = 64;
  static uint8_t planeChunk[kChunk];
  if (prev == kBlackOldRamSentinel()) {
    memset(planeChunk, 0x00, kChunk);  // 全黑常量流
    bus.cmd(0x10);
    for (uint32_t off = 0; off < _bufferSize; off += kChunk) {
      const uint16_t n = (off + kChunk <= _bufferSize)
                             ? kChunk
                             : static_cast<uint16_t>(_bufferSize - off);
      bus.data(planeChunk, n);
    }
  } else if (prev == nullptr && _skipOldRamWrite) {
    // 黑基常驻：0x10 保持建立帧写入的全黑，本帧不写（DU/GC 对比 黑 old vs 新帧）。
  } else if (prev != nullptr) {
    writeOldFrame(bus, prev);
  } else {
    memset(planeChunk, 0xFF, kChunk);  // 全白常量流
    bus.cmd(0x10);
    for (uint32_t off = 0; off < _bufferSize; off += kChunk) {
      const uint16_t n = (off + kChunk <= _bufferSize)
                             ? kChunk
                             : static_cast<uint16_t>(_bufferSize - off);
      bus.data(planeChunk, n);
    }
  }
  // 0x04：POWER ON（开启内部电荷泵高压），等 BUSY 释放后再载波形（每帧 reset 后高压已关，必须重开）。
  //   [2026-10-23 电荷泵卡死恢复] 原为裸 cmd(0x04)+waitBusy, 30s 超时后照常载 LUT/写帧/发
  //   0x17 刷新 → 电荷泵未就绪/爬升中执行波形, 驱动电压不足, 把整屏刷成"暗灰底+横向条带"
  //   花屏(双稳态驻留)。现改为: 等待 >2s 判定 booster 卡死 → hardPowerCyclePanel 硬断电
  //   重启 + sendConfig 重配 + 重试一次; 重试仍卡死则【放弃本帧】(不发 0x17, 面板保留旧画面)。
  bus.cmd(0x04);
  uint32_t pumpT0 = millis();
  bus.waitBusy("ssd1680_42 config-0x04");
  if (millis() - pumpT0 > kPumpReadyAbnormalMs) {
    Serial.printf("[EPD][42] pump 0x04 stuck (%lu ms), hard power-cycle + retry\n",
                  (unsigned long)(millis() - pumpT0));
    hardPowerCyclePanel(bus);
    sendConfig(bus);  // 面板已冷启动, 寄存器(PSR/TRES/电源)必须重新下发
    bus.cmd(0x04);
    pumpT0 = millis();
    bus.waitBusy("ssd1680_42 config-0x04 retry");
    if (millis() - pumpT0 > kPumpReadyAbnormalMs) {
      Serial.printf("[EPD][42] pump STILL stuck after retry (%lu ms), SKIP frame to preserve panel\n",
                    (unsigned long)(millis() - pumpT0));
      powerOff(bus);  // 收尾断面板逻辑电(幂等), 与正常路径终态一致
      _screenOn = false;
      return;         // 放弃本帧: 不发 0x17, 双稳态屏保留旧画面。注: FreeInkDisplay 侧仍会把
                      // _prevFb 记为新帧, 基准短暂失配 → 后续一次 forceFullClear 即重建干净差分。
    }
    Serial.println("[EPD][42] pump recovered after power-cycle");
  }

  // ⑤ LUT：4.2" 参考固定 CDI/VCOM = 0xD7（GC/DU 共用），与 3.98" 的 0x97 不同。
  //   [2026-11-17 黑基残影修复] 黑基常驻的 DU 帧改用 BB 组黑驱加强表，清掉"新帧要黑但被轻推
  //   1 帧只到深灰"的浅字/残影；GC 全清帧与常规 DU 帧均不受影响。未定义 FLASH_SOFT_DU 时
  //   黑基表不编入，编译期恒走 LUT_DU_42，二进制回到接入前形态。
#ifdef FLASH_SOFT_DU
  const uint8_t* lut = useGc ? LUT_GC_42 : (_skipOldRamWrite ? LUT_DU_42_BLACKBASE : LUT_DU_42);
  const char* duModeName = _skipOldRamWrite ? "DU-BB14(diff)" : "DU(diff)";
#else
  const uint8_t* lut = useGc ? LUT_GC_42 : LUT_DU_42;
  const char* duModeName = "DU(diff)";
#endif
  loadLut(bus, lut, 0xD7);
  Serial.printf("[REFRESH] panel=%dx%d mode=%s\n", _w, _h, useGc ? "GC(full-clear)" : duModeName);

  // ⑥ 写新帧(0x13) → 刷新(0x17 + 0xA5) → BUSY 等待。注意：4.2" 刷新命令是 0x17+0xA5，非 3.98" 的 0x12。
  writeFrame(bus, fb);
  bus.cmd(0x17);
  bus.data(0xA5);
  bus.waitRefreshComplete("ssd1680_42 refresh");

  // ⑦ 刷新结束受控关高压(0x02)并等 BUSY 释放，再切 VDDIO，修复双稳态画面缓慢变浅（同 3.98" 模型）。
  bus.cmd(0x02);
  bus.waitBusy("ssd1680_42 power-off");
  powerOff(bus);
  _screenOn = false;
}

void SSD1680_42Driver::displayWindow(EpdBus& bus, const uint8_t* fb, const uint8_t* prev,
                                     uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool turnOff) {
  // 作用：窗口化 DU 局部刷新（选中行高亮等）。仅刷 fb 的列带 [x/8,(x+w-1)/8]，Y 窗口保持控制器默认全高。
  //       行序反转规则与 writeFrame 一致（物理行 row = fb 行 _h-1-row）。
  (void)y;     // 仅支持全高列带：忽略 y（应恒为 0）
  (void)h;     // 仅支持全高列带：忽略 h（应恒为全帧高）
  (void)turnOff;

  powerOn(bus);   // ① 断言 BKLT
  bus.reset();    // ② RST 脉冲
  sendConfig(bus);// ③ 面板寄存器配置（Y 窗口保持默认全高）

  // ④ 设 RAM X(列) 地址窗口为列带（字节单位，夹紧到 [0,_wb-1]）
  const uint16_t x0b = static_cast<uint16_t>(x / 8);
  uint16_t x1b = static_cast<uint16_t>((x + w - 1) / 8);
  if (x1b >= _wb) x1b = static_cast<uint16_t>(_wb - 1);
  bus.cmd(0x44); bus.data(static_cast<uint8_t>(x0b & 0xFF));  // RAM X start (byte)
  bus.cmd(0x45); bus.data(static_cast<uint8_t>(x1b & 0xFF));  // RAM X end   (byte)

  constexpr uint16_t kChunk = 64;
  const uint16_t bandBytes = static_cast<uint16_t>(x1b - x0b + 1);  // 每行字节数

  // ⑤ 旧 RAM(0x10) 写列带：prev 非空写上一帧列带，否则写全白（单缓冲）。
  {
    if (prev != nullptr) {
      bus.cmd(0x10);
      for (uint32_t row = 0; row < _h; ++row) {
        const uint8_t* rowPtr = prev + static_cast<uint32_t>(_h - 1 - row) * _wb + x0b;
        for (uint16_t off = 0; off < bandBytes; off += kChunk) {
          const uint16_t n = (off + kChunk <= bandBytes) ? kChunk : static_cast<uint16_t>(bandBytes - off);
          bus.data(rowPtr + off, n);
        }
      }
    } else {
      static uint8_t white[kChunk];
      memset(white, 0xFF, kChunk);
      bus.cmd(0x10);
      for (uint32_t row = 0; row < _h; ++row) {
        const uint8_t* rowPtr = fb + static_cast<uint32_t>(_h - 1 - row) * _wb + x0b;
        for (uint16_t off = 0; off < bandBytes; off += kChunk) {
          const uint16_t n = (off + kChunk <= bandBytes) ? kChunk : static_cast<uint16_t>(bandBytes - off);
          bus.data(rowPtr + off, n);
        }
      }
    }
  }
  // 0x04：POWER ON（同 display()）
  bus.cmd(0x04);
  bus.waitBusy("ssd1680_42 window-0x04");

  // ⑥ LUT：局部刷新用 DU 差分，CDI/VCOM = 0xD7（4.2" 固定值）。
  loadLut(bus, LUT_DU_42, 0xD7);
  Serial.printf("[REFRESH] panel=%dx%d mode=DU(window) fbColumn=(%d..%d)\n", _w, _h, (int)x0b, (int)x1b);

  // ⑦ 新帧(0x13) 写列带数据（行序反转同上）
  bus.cmd(0x13);
  for (uint32_t row = 0; row < _h; ++row) {
    const uint8_t* rowPtr = fb + static_cast<uint32_t>(_h - 1 - row) * _wb + x0b;
    for (uint16_t off = 0; off < bandBytes; off += kChunk) {
      const uint16_t n = (off + kChunk <= bandBytes) ? kChunk : static_cast<uint16_t>(bandBytes - off);
      bus.data(rowPtr + off, n);
    }
  }
  // 刷新：0x17 + 0xA5（4.2" 专属）
  bus.cmd(0x17);
  bus.data(0xA5);
  bus.waitRefreshComplete("ssd1680_42 window refresh");

  // ⑧ 复位 RAM X 窗口为全宽，避免影响后续 display() 全量写入
  bus.cmd(0x44); bus.data(0x00);
  bus.cmd(0x45); bus.data(static_cast<uint8_t>(_wb - 1));

  // ⑨ 受控关高压 + 断电（同 display()）
  bus.cmd(0x02);
  bus.waitBusy("ssd1680_42 power-off");
  powerOff(bus);
  _screenOn = false;
}

void SSD1680_42Driver::deepSleep(EpdBus& bus) {
  // 作用：受控关高压(0x02)→等 BUSY→进 Deep Sleep(0x07+0xA5)→切 VDDIO，修复断电后画面缓慢变浅。
  //       流程与 3.98" 一致（同板型 BKLT 电源模型），仅 Deep Sleep 命令数据相同（0x07+0xA5）。
  bus.cmd(0x02);
  bus.waitBusy("ssd1680_42 power-off");
  bus.cmd(0x07);
  bus.data(0xA5);
  powerOff(bus);        // 切掉面板逻辑使能脚；双稳态墨水屏保留最后画面
  _screenOn = false;
}

PanelDriver& ssd1680_42Driver() {
  static SSD1680_42Driver instance;
  return instance;
}

}  // namespace freeink
