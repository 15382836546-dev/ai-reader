#pragma once

#include <cstdint>
#include <cstring>

struct BmpHeader;

// Helper functions
uint8_t quantize(int gray, int x, int y);
uint8_t quantizeSimple(int gray);
uint8_t quantize1bit(int gray, int x, int y);
// 全范围噪声抖动: 与 quantize1bit 同样用整数哈希产阈值(无规则网纹, 不会与上游抖动打拍),
//   但阈值取满 0..255, 使 P(白) = gray/255 —— 灰阶线性还原。quantize1bit 的阈值被压在
//   64..192 的窄带里, 亮部/暗部会被压平(S 曲线), 暗背景图会整体偏黑, 不适合做灰阶->B/W 的还原。
uint8_t quantize1bitWide(int gray, int x, int y);
int adjustPixel(int gray);

enum class BmpRowOrder { BottomUp, TopDown };

// Populates a 1-bit BMP header in the provided memory.
void createBmpHeader(BmpHeader* bmpHeader, int width, int height, BmpRowOrder rowOrder);

// 1-bit Atkinson dithering - better quality than noise dithering for thumbnails
// Error distribution pattern (same as 2-bit but quantizes to 2 levels):
//     X  1/8 1/8
// 1/8 1/8 1/8
//     1/8
class Atkinson1BitDitherer {
 public:
  explicit Atkinson1BitDitherer(int width) : width(width) {
    errorRow0 = new int16_t[width + 4]();  // Current row
    errorRow1 = new int16_t[width + 4]();  // Next row
    errorRow2 = new int16_t[width + 4]();  // Row after next
  }

  ~Atkinson1BitDitherer() {
    delete[] errorRow0;
    delete[] errorRow1;
    delete[] errorRow2;
  }

  // EXPLICITLY DELETE THE COPY CONSTRUCTOR
  Atkinson1BitDitherer(const Atkinson1BitDitherer& other) = delete;

  // EXPLICITLY DELETE THE COPY ASSIGNMENT OPERATOR
  Atkinson1BitDitherer& operator=(const Atkinson1BitDitherer& other) = delete;

  uint8_t processPixel(int gray, int x) {
    // Apply brightness/contrast/gamma adjustments
    gray = adjustPixel(gray);

    // Add accumulated error
    int adjusted = gray + errorRow0[x + 2];
    if (adjusted < 0) adjusted = 0;
    if (adjusted > 255) adjusted = 255;

    // Quantize to 2 levels (1-bit): 0 = black, 1 = white
    uint8_t quantized;
    int quantizedValue;
    if (adjusted < 128) {
      quantized = 0;
      quantizedValue = 0;
    } else {
      quantized = 1;
      quantizedValue = 255;
    }

    // Calculate error (only distribute 6/8 = 75%)
    int error = (adjusted - quantizedValue) >> 3;  // error/8

    // Distribute 1/8 to each of 6 neighbors
    errorRow0[x + 3] += error;  // Right
    errorRow0[x + 4] += error;  // Right+1
    errorRow1[x + 1] += error;  // Bottom-left
    errorRow1[x + 2] += error;  // Bottom
    errorRow1[x + 3] += error;  // Bottom-right
    errorRow2[x + 2] += error;  // Two rows down

    return quantized;
  }

  void nextRow() {
    int16_t* temp = errorRow0;
    errorRow0 = errorRow1;
    errorRow1 = errorRow2;
    errorRow2 = temp;
    memset(errorRow2, 0, (width + 4) * sizeof(int16_t));
  }

  void reset() {
    memset(errorRow0, 0, (width + 4) * sizeof(int16_t));
    memset(errorRow1, 0, (width + 4) * sizeof(int16_t));
    memset(errorRow2, 0, (width + 4) * sizeof(int16_t));
  }

 private:
  int width;
  int16_t* errorRow0;
  int16_t* errorRow1;
  int16_t* errorRow2;
};

// 【作用】Floyd–Steinberg 1-bit 误差扩散抖动器 —— 把 8bit 灰度【直接】量化成纯黑白(2 级),
//   用于 e39p1 这类 SSD1680 纯 B/W 屏的关机/休眠壁纸(无灰度能力, 4 级灰阶最终还得再压一次)。
//   [2026-09-04] 用户明确要求 FS 方案。此前链路是"Atkinson 抖到 2-bit → 再由 GfxRenderer 二次
//   量化到 1bpp", 属【双重抖动】: 第二次量化用噪声阈值, 在已抖动过的图上再撒一遍随机点 →
//   暗部出现颗粒感。改成本类后是【单级】误差扩散到底, 无二次量化。
//   与 Atkinson1BitDitherer 的区别: Atkinson 只扩散 6/8=75% 的误差(丢弃 25%), 对比度更高、
//   暗部更"实"但有轻微细节损失; FS 扩散 16/16=100%(7+3+5+1), 阶调最完整、细节最多。
//   【内存】2 行 × (width+2) × sizeof(int16_t): 552 宽约 2.2KB, 768 宽约 3.1KB —— 远小于
//   PNGdec 解码器的 59KB, 在关机时刻的碎片堆里也放得下。
class FloydSteinberg1BitDitherer {
 public:
  // 【作用】构造: 分配两行误差缓冲并清零。
  // 【入参】width — 输出图像宽度(像素)。缓冲各多开 2 格作左右哨兵, 见 processPixel 索引说明。
  // 【返回值】无(构造函数)。
  explicit FloydSteinberg1BitDitherer(int width) : width(width) {
    // 作用: new int16_t[n]() —— 带括号的 () 是【值初始化】, 把所有元素置 0(不写括号则是
    //       未初始化的垃圾值, 首行就会把随机误差叠进图像)。
    errCur = new int16_t[width + 2]();   // 当前行累积误差
    errNext = new int16_t[width + 2]();  // 下一行累积误差
  }

  // 【作用】析构: 释放两行误差缓冲, 防内存泄漏(本对象是每次转换 new 出来的)。
  // 【入参】无。【返回值】无。
  ~FloydSteinberg1BitDitherer() {
    delete[] errCur;
    delete[] errNext;
  }

  // 显式删除拷贝构造/赋值: 内部持有裸指针, 允许拷贝会产生双重释放(同 Atkinson1BitDitherer 约定)。
  FloydSteinberg1BitDitherer(const FloydSteinberg1BitDitherer& other) = delete;
  FloydSteinberg1BitDitherer& operator=(const FloydSteinberg1BitDitherer& other) = delete;

  // 【作用】处理单个像素: 叠加已累积误差 → 量化成黑/白 → 把量化误差按 7/3/5/1 权重扩散给右邻域。
  //   【索引约定】errCur[x+1] 表示"当前像素位置"的累积误差。故:
  //     errCur [x+2] = 右(x+1 方向)          —— 权重 7/16
  //     errNext[x+0] = 左下(相对当前是 x-1)  —— 权重 3/16
  //     errNext[x+1] = 正下                  —— 权重 5/16
  //     errNext[x+2] = 右下                  —— 权重 1/16
  //   两行缓冲各开 width+2 格: x 取到 width-1 时最大下标为 x+2 = width+1, 不越界。
  // 【入参】gray — 当前像素灰度 0..255(0=黑, 255=白); x — 当前像素在行内的列号(0 起)。
  // 【返回值】uint8_t — 0=黑, 1=白(调用方直接把它当 bit 写进 1-bit BMP: 1 对应调色板白色)。
  uint8_t processPixel(int gray, int x) {
    // 作用: adjustPixel(gray) —— 亮度/对比度/gamma 调整; USE_BRIGHTNESS=false 时是恒等变换(见 .cpp)。
    gray = adjustPixel(gray);

    // 作用: 叠加本像素位置此前累积到的误差(来自左邻、左上、正上、右上四个方向的扩散)。
    int adjusted = gray + errCur[x + 1];
    if (adjusted < 0) adjusted = 0;    // 钳位: 误差累积可能越界, 不钳会量化出反向结果
    if (adjusted > 255) adjusted = 255;

    // 作用: 硬量化到 2 级 —— 与 Atkinson1BitDitherer 同一阈值 128, 保证两种抖动器色调一致。
    uint8_t quantized;
    int quantizedValue;
    if (adjusted < 128) {
      quantized = 0;         // 黑
      quantizedValue = 0;
    } else {
      quantized = 1;         // 白
      quantizedValue = 255;
    }

    // 作用: 计算量化误差(有符号: 正=比实际偏白, 负=比实际偏黑), 按 FS 权重 7/3/5/1 扩散。
    //       用算术右移 >>4 代替 /16: Xtensa 无硬件除法器, 编译期常量除法虽会被优化成移位,
    //       但显式写出可确保在任何优化等级下都不调用软件除法例程。
    const int error = adjusted - quantizedValue;
    errCur[x + 2] += static_cast<int16_t>((error * 7) >> 4);   // 右        7/16
    errNext[x + 0] += static_cast<int16_t>((error * 3) >> 4);  // 左下      3/16
    errNext[x + 1] += static_cast<int16_t>((error * 5) >> 4);  // 正下      5/16
    errNext[x + 2] += static_cast<int16_t>((error * 1) >> 4);  // 右下      1/16

    return quantized;
  }

  // 【作用】换行: 把"下一行"滚动成"当前行", 并清空新的下一行缓冲(下一行此刻还没累积任何误差)。
  //   【入参】无。【返回值】无。
  //   注意: 只清 errNext; errCur(原 errNext)带着上轮扩散进来的误差, 必须保留 —— 这正是
  //   误差能跨行传播的关键, 清错行会让每行独立量化, 退化成硬阈值。
  void nextRow() {
    int16_t* temp = errCur;
    errCur = errNext;
    errNext = temp;
    memset(errNext, 0, (width + 2) * sizeof(int16_t));
  }

  // 【作用】复位两行误差缓冲(同一张图重新开始时调用, 避免上张图的尾部误差渗进来)。
  // 【入参】无。【返回值】无。
  void reset() {
    memset(errCur, 0, (width + 2) * sizeof(int16_t));
    memset(errNext, 0, (width + 2) * sizeof(int16_t));
  }

 private:
  int width;
  int16_t* errCur;
  int16_t* errNext;
};

// Atkinson dithering - distributes only 6/8 (75%) of error for cleaner results
// Error distribution pattern:
//     X  1/8 1/8
// 1/8 1/8 1/8
//     1/8
// Less error buildup = fewer artifacts than Floyd-Steinberg
class AtkinsonDitherer {
 public:
  explicit AtkinsonDitherer(int width) : width(width) {
    errorRow0 = new int16_t[width + 4]();  // Current row
    errorRow1 = new int16_t[width + 4]();  // Next row
    errorRow2 = new int16_t[width + 4]();  // Row after next
  }

  ~AtkinsonDitherer() {
    delete[] errorRow0;
    delete[] errorRow1;
    delete[] errorRow2;
  }
  // **1. EXPLICITLY DELETE THE COPY CONSTRUCTOR**
  AtkinsonDitherer(const AtkinsonDitherer& other) = delete;

  // **2. EXPLICITLY DELETE THE COPY ASSIGNMENT OPERATOR**
  AtkinsonDitherer& operator=(const AtkinsonDitherer& other) = delete;

  uint8_t processPixel(int gray, int x) {
    // Add accumulated error
    int adjusted = gray + errorRow0[x + 2];
    if (adjusted < 0) adjusted = 0;
    if (adjusted > 255) adjusted = 255;

    // Quantize to 4 levels
    uint8_t quantized;
    int quantizedValue;
    if (false) {  // original thresholds
      if (adjusted < 43) {
        quantized = 0;
        quantizedValue = 0;
      } else if (adjusted < 128) {
        quantized = 1;
        quantizedValue = 85;
      } else if (adjusted < 213) {
        quantized = 2;
        quantizedValue = 170;
      } else {
        quantized = 3;
        quantizedValue = 255;
      }
    } else {  // fine-tuned to X4 eink display
      if (adjusted < 30) {
        quantized = 0;
        quantizedValue = 15;
      } else if (adjusted < 50) {
        quantized = 1;
        quantizedValue = 30;
      } else if (adjusted < 140) {
        quantized = 2;
        quantizedValue = 80;
      } else {
        quantized = 3;
        quantizedValue = 210;
      }
    }

    // Calculate error (only distribute 6/8 = 75%)
    int error = (adjusted - quantizedValue) >> 3;  // error/8

    // Distribute 1/8 to each of 6 neighbors
    errorRow0[x + 3] += error;  // Right
    errorRow0[x + 4] += error;  // Right+1
    errorRow1[x + 1] += error;  // Bottom-left
    errorRow1[x + 2] += error;  // Bottom
    errorRow1[x + 3] += error;  // Bottom-right
    errorRow2[x + 2] += error;  // Two rows down

    return quantized;
  }

  void nextRow() {
    int16_t* temp = errorRow0;
    errorRow0 = errorRow1;
    errorRow1 = errorRow2;
    errorRow2 = temp;
    memset(errorRow2, 0, (width + 4) * sizeof(int16_t));
  }

  void reset() {
    memset(errorRow0, 0, (width + 4) * sizeof(int16_t));
    memset(errorRow1, 0, (width + 4) * sizeof(int16_t));
    memset(errorRow2, 0, (width + 4) * sizeof(int16_t));
  }

 private:
  int width;
  int16_t* errorRow0;
  int16_t* errorRow1;
  int16_t* errorRow2;
};

// Floyd-Steinberg error diffusion dithering with serpentine scanning
// Serpentine scanning alternates direction each row to reduce "worm" artifacts
// Error distribution pattern (left-to-right):
//       X   7/16
// 3/16 5/16 1/16
// Error distribution pattern (right-to-left, mirrored):
// 1/16 5/16 3/16
//      7/16  X
class FloydSteinbergDitherer {
 public:
  explicit FloydSteinbergDitherer(int width) : width(width), rowCount(0) {
    errorCurRow = new int16_t[width + 2]();  // +2 for boundary handling
    errorNextRow = new int16_t[width + 2]();
  }

  ~FloydSteinbergDitherer() {
    delete[] errorCurRow;
    delete[] errorNextRow;
  }

  // **1. EXPLICITLY DELETE THE COPY CONSTRUCTOR**
  FloydSteinbergDitherer(const FloydSteinbergDitherer& other) = delete;

  // **2. EXPLICITLY DELETE THE COPY ASSIGNMENT OPERATOR**
  FloydSteinbergDitherer& operator=(const FloydSteinbergDitherer& other) = delete;

  // Process a single pixel and return quantized 2-bit value
  // x is the logical x position (0 to width-1), direction handled internally
  uint8_t processPixel(int gray, int x) {
    // Add accumulated error to this pixel
    int adjusted = gray + errorCurRow[x + 1];

    // Clamp to valid range
    if (adjusted < 0) adjusted = 0;
    if (adjusted > 255) adjusted = 255;

    // Quantize to 4 levels (0, 85, 170, 255)
    uint8_t quantized;
    int quantizedValue;
    if (false) {  // original thresholds
      if (adjusted < 43) {
        quantized = 0;
        quantizedValue = 0;
      } else if (adjusted < 128) {
        quantized = 1;
        quantizedValue = 85;
      } else if (adjusted < 213) {
        quantized = 2;
        quantizedValue = 170;
      } else {
        quantized = 3;
        quantizedValue = 255;
      }
    } else {  // fine-tuned to X4 eink display
      if (adjusted < 30) {
        quantized = 0;
        quantizedValue = 15;
      } else if (adjusted < 50) {
        quantized = 1;
        quantizedValue = 30;
      } else if (adjusted < 140) {
        quantized = 2;
        quantizedValue = 80;
      } else {
        quantized = 3;
        quantizedValue = 210;
      }
    }

    // Calculate error
    int error = adjusted - quantizedValue;

    // Distribute error to neighbors (serpentine: direction-aware)
    if (!isReverseRow()) {
      // Left to right: standard distribution
      // Right: 7/16
      errorCurRow[x + 2] += (error * 7) >> 4;
      // Bottom-left: 3/16
      errorNextRow[x] += (error * 3) >> 4;
      // Bottom: 5/16
      errorNextRow[x + 1] += (error * 5) >> 4;
      // Bottom-right: 1/16
      errorNextRow[x + 2] += (error) >> 4;
    } else {
      // Right to left: mirrored distribution
      // Left: 7/16
      errorCurRow[x] += (error * 7) >> 4;
      // Bottom-right: 3/16
      errorNextRow[x + 2] += (error * 3) >> 4;
      // Bottom: 5/16
      errorNextRow[x + 1] += (error * 5) >> 4;
      // Bottom-left: 1/16
      errorNextRow[x] += (error) >> 4;
    }

    return quantized;
  }

  // Call at the end of each row to swap buffers
  void nextRow() {
    // Swap buffers
    int16_t* temp = errorCurRow;
    errorCurRow = errorNextRow;
    errorNextRow = temp;
    // Clear the next row buffer
    memset(errorNextRow, 0, (width + 2) * sizeof(int16_t));
    rowCount++;
  }

  // Check if current row should be processed in reverse
  bool isReverseRow() const { return (rowCount & 1) != 0; }

  // Reset for a new image or MCU block
  void reset() {
    memset(errorCurRow, 0, (width + 2) * sizeof(int16_t));
    memset(errorNextRow, 0, (width + 2) * sizeof(int16_t));
    rowCount = 0;
  }

 private:
  int width;
  int rowCount;
  int16_t* errorCurRow;
  int16_t* errorNextRow;
};
