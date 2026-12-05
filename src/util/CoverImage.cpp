// 云端书籍封面图解码工具实现。
//
// 引入的头文件及其提供的【宏 / 类型 / 函数】：
//   cstdint        -> uint8_t / uint16_t / int32_t 等定宽整数类型。
//   cstring        -> memcpy / memset 等内存操作。
//   HalStorage.h   -> 全局 Storage 对象（readFile 读取 SD 文件字节）。
//   JPEGDEC.h      -> JPEGDEC 类：openRAM()/decode()/getWidth()/getHeight()，
//                     JPEG_DRAW_CALLBACK / JPEGDRAW（pPixels 为 RGB565，iBpp=16）。
//   PNGdec.h       -> PNG 类：openRAM()/decode()/getWidth()/getHeight()/getLineAsRGB565()，
//                     PNG_DRAW_CALLBACK / PNGDRAW（pPixels 为原生格式，逐行回调）。
//
// 设计要点（无 PSRAM / 渲染任务栈仅 8KB）：
//   • 解码器对象（JPEGDEC / PNGdec 实例分别 ~17.5KB / ~47KB）一律在【堆】上分配，绝不作为
//     栈局部变量（否则会冲垮 8KB 渲染任务栈）。
//   • 解码通过回调【流式】完成：源图逐块/逐行回调，直接在回调里按缩放比写入一张很小的
//     1bpp 目标位图（最大几十 KB 字节），不申请整张源图的 RGB565 帧缓冲。
//   • 回调用文件静态指针 s_job 取任务上下文（decode 同步、单渲染任务串行，安全）。

#include "CoverImage.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include <esp_heap_caps.h>  // heap_caps_get_free_size(MALLOC_CAP_8BIT)：查询内部 DRAM 剩余（无 PSRAM 工程用它判断堆水位）

#include <Logging.h>          // LOG_INF：堆不足时打点（printf 风格，字符串用 .c_str()）

#include <HalStorage.h>

#include "TaskWatchdog.h"     // resetTaskWatchdogIfSubscribed()：FS 行累积是长循环, 周期喂狗防 TWDT

#include "JPEGDEC.h"
#include "PNGdec.h"

namespace CoverImage {

namespace {

// Floyd–Steinberg 行流式误差扩散抖动器（完整定义见下方 "FS 抖动器" 段）。
struct FsDither;

// 一次解码任务的上下文：解码回调与缩放/旋转/反转逻辑共享。
struct Job {
  int srcW = 0;           // 源图像宽（openRAM 后由 getWidth 填充）
  int srcH = 0;           // 源图像高
  int fitW = 0;           // 未旋转贴合盒子宽（U.w）
  int fitH = 0;           // 未旋转贴合盒子高（U.h）
  int fw = 0;             // 按比例缩放后的实际绘制宽（≤ fitW，letterbox 留白）
  int fh = 0;             // 按比例缩放后的实际绘制高
  int offX = 0;           // 留白偏移 X
  int offY = 0;           // 留白偏移 Y
  int tmpRowBytes = 0;    // 临时位图每行字节数
  uint8_t* tmp = nullptr; // fitW x fitH 的 1bpp MSB-first 缓冲（bit0=墨），初始化全白
  PNG* png = nullptr;      // PNG 解码器指针（getLineAsRGB565 需要）

  // —— Route A 直写模式字段 ——
  bool rotate90CCW = false;  // 是否逆时针旋转 90°（需在 plot/产出时应用）
  bool invert = false;       // 是否色彩反转
  bool direct = false;       // 直写模式：跳过 tmp/outBmp, 像素经 plot 直接交调用方
  std::function<void(int, int, bool)> plot;  // 直写回调: plot(输出图x, 输出图y, ink=true黑)
  FsDither* fs = nullptr;    // [2026-09-03] FS 误差扩散抖动器; nullptr 或内部 degraded 时回退 Bayer
  const uint8_t* gammaLut = nullptr;  // [2026-09-16] 照片路径 gamma 加深 LUT; nullptr = 恒等(封面/壁纸不传)
  bool halftone = false;     // [2026-09-16] 照片路径印刷式聚集网点抖动; false = 保持 FS/Bayer(封面/壁纸)
  bool coverFit = false;     // [2026-09-20] 满屏裁剪模式: true=按 max 缩放比铺满贴合盒并居中裁掉超界
                             // (图片查看器照片用); false=contain 留白(封面/壁纸, 原行为)
  // —— [2026-09-21] JPEG 横向分块重组缓冲(修复 FS 被误降级, 见 jpegDraw 处注释) ——
  uint8_t* grp = nullptr;    // 当前 MCU 行组灰度暂存(srcW*grpH 字节, 堆); nullptr=不重组
                             // (整宽单块回调 / 首块时申请失败 / 超出 kMaxGrpBuf 上限)
  int grpH = 0;              // 行组高(=该组回调块 iHeight, 同组一致; 末组可能被裁小)
  int grpY0 = -1;            // 正在累积的行组源 y0; -1=当前无累积中行组
};

// 解码期间被回调引用的当前任务（decode 同步、渲染任务串行，安全）。
Job* s_job = nullptr;

// [DIAG 2026-09-07] JPEG 解码回调计数：诊断"解码返回成功但画面全白"。
//   若 decode 返回 ok 但本计数 == 0，说明 open/decode 走了不回调像素的路径（或回调被吞）；
//   若回调了但 plottedInk（见 ImageViewerActivity 的 plot lambda）== 0，则是抖动/落点层没写黑点；
//   若两者都正常，问题就在推屏/面板层。由 decodeTo1bppFromFile 进入 JPEG 解码前清零，解码后读取。
static int s_dbgDrawCalls = 0;

// [2026-09-03] 最近一次 JPEG 解码失败的错误码(JPEGDEC::getLastError 枚举值)。
//   供 SleepActivity 等上层在解码失败时透传根因(渐进式/CMYK/算术编码/堆不足等), 否则只看到
//   "decode failed" 而拿不到 JPEGDEC 内部 err 码。每次进入 decode 前不清零(沿用上一次失败值
//   也无害, 因为上层只在 ok==false 时读取)。
static int g_lastJpegErr = 0;

// [2026-09-07] 最近一次 PNG 解码失败的错误码(PNGdec::getLastError 枚举值, 见 PNGdec.h)。
//   与 g_lastJpegErr 同款: 上层(如 ImageViewerActivity)在 decodeTo1bpp* 返回 false 时读它透传根因,
//   否则只能给用户看笼统的 "Unsupported or corrupt image", 无法区分【堆不足】与【文件损坏 /
//   格式不支持】—— 两者处置完全不同(前者靠降级/换尺寸, 后者只能换图)。
//   0=SUCCESS / 1=INVALID_PARAMETER / 2=DECODE_ERROR / 3=MEM_ERROR / 4=NO_BUFFER /
//   5=UNSUPPORTED_FEATURE / 6=INVALID_FILE / 7=TOO_BIG / 8=QUIT_EARLY。
static int g_lastPngErr = 0;

// 8x8 有序抖动(Bayer)阈值矩阵, 值域 0..63。[2026-09-03] 用于替换 plotPixel 里的硬阈值 128:
//   把"亮度<128 一刀切成黑"改为"阈值随目标像素坐标周期变化", 中间调区域按亮度比例撒白点,
//   视觉平均成灰色 —— 暗背景(如咖啡馆 lum≈40~90)不再整片糊成黑块, 能保留货架/灯光等细节。
//   选有序抖动而非 Floyd-Steinberg 误差扩散的原因: JPEG 回调按 MCU 块序到达(非严格逐行),
//   误差扩散要求光栅序+误差缓冲(无 PSRAM 下额外几 KB 不划算); Bayer 阈值只依赖目标坐标,
//   与像素回调顺序无关、零额外 RAM, 且缩放重采样时同目标像素多次命中结果一致(幂等)。
constexpr uint8_t kBayer8x8[64] = {
     0, 32,  8, 40,  2, 34, 10, 42,
    48, 16, 56, 24, 50, 18, 58, 26,
    12, 44,  4, 36, 14, 46,  6, 38,
    60, 28, 52, 20, 62, 30, 54, 22,
     3, 35, 11, 43,  1, 33,  9, 41,
    51, 19, 59, 27, 49, 17, 57, 25,
    15, 47,  7, 39, 13, 45,  5, 37,
    63, 31, 55, 23, 61, 29, 53, 21,
};

// [2026-09-16] 8x8 聚集网点(clustered-dot)阈值矩阵, 值域 0..63 的完美排列(sum=2016 已验证)。
//   与 Bayer/FS 的【分散式】散点相反: 同样的墨量聚成少数【实心点团】(45° 双点经典印刷屏)。
//   为什么照片路径要换它: e-ink 上孤立 1px 散点物理渲染不饱满(实测仅约 6 成墨量)且光学弥散,
//   FS 在亮区(如天空)也按均值撒孤立点 → 整屏呈"灰蒙蒙细密网"(实拍对比商业阅读器差距即在此)。
//   聚集网点把墨聚成 2x3 以上的实心团 —— 点团渲染为【全黑】, 亮区只剩少量干净点团(不再满面
//   网纹), 暗部成片实黑, 中间调呈报纸印刷质感 —— 这是 1bpp 硬件上最接近真灰阶设备的观感。
//   阈值用法与 kBayer8x8 相同: t = v*4+2 (2..254), lum < t 落墨。仅 ImageViewer 照片路径启用
//   (Job.halftone), 封面/壁纸仍走 FS/Bayer 不受影响。
constexpr uint8_t kCluster8x8[64] = {
    24, 10, 12, 26, 35, 47, 49, 37,
     8,  0,  2, 14, 45, 59, 61, 51,
    22,  6,  4, 16, 43, 57, 63, 53,
    30, 20, 18, 28, 33, 41, 55, 39,
    34, 46, 48, 36, 25, 11, 13, 27,
    44, 58, 60, 50,  9,  1,  3, 15,
    42, 56, 62, 52, 23,  7,  5, 17,
    32, 40, 54, 38, 31, 21, 19, 29,
};

// 堆水位前置判断：本工程 -fno-exceptions，operator new 失败会直接 std::terminate → abort() → reboot，
// 无法用 try/catch 兜底。故解码前按当前剩余内部 DRAM 动态决定可解码的最大尺寸，不足则直接返回 false
// （绝不 new 解码器/缓冲区）。解码器对象本身(PNG ~47KB / JPEG ~17.5KB)无论输出多大都要分配，是硬性下限。
//   kMinFreeForLoad: loadFromSd 读文件前判定，需容纳"文件缓冲 + 解码器(~40KB) + 其它(~10KB)"。
//   解码器的硬性下限改由 shrinkFitToHeap 按当前剩余堆动态判定(见下方)。
constexpr size_t kMinFreeForLoad = 90 * 1024;

// 作用: 判断内部 DRAM 是否还有至少 need 字节可用(无 PSRAM 工程用 MALLOC_CAP_8BIT 查内部 RAM 水位)。
// 入参: need —— 需要的空闲字节下限(调用方给 kMinFreeForLoad 等阈值)。
// 返回值: true=堆还有余量(可安全解码/分配), false=余量不足(应放弃, 避免 new 失败触发 terminate→reboot)。
// 依赖: esp_heap_caps.h 的 heap_caps_get_free_size(MALLOC_CAP_8BIT)(本文件已 include, 见 line 28)。
static bool heapHasRoom(size_t need) {
  return heap_caps_get_free_size(MALLOC_CAP_8BIT) >= need;
}

// 作用: 按当前剩余 DRAM 与解码器硬性下限, 收缩 fit 尺寸(保持宽高比), 使解码能成功且绝不 OOM/重启。
//       解码器对象本身(PNG ~47KB / JPEG ~17.5KB)无论输出多大都要分配, 是硬性下限, 无法靠缩小输出规避。
// 入参: isPng —— 是否为 PNG(决定解码器下限); outW/outH —— [输入输出]请求/实际 fit 尺寸(旋转前盒子);
//       direct —— 是否 Route A 直写模式。直写模式无需 tmp/outBmp 全帧分配, 只要解码器对象能放下
//       即可解全屏, 故不再因"产出相位" shrink(否则会无谓地把全屏缩成缩略图)。
// 返回值: 无; 若剩余堆连最小尺寸(64x80)都放不下解码器, 将 outW/outH 置 0 表示不可解码。
static void shrinkFitToHeap(bool isPng, int& outW, int& outH, bool direct) {
  // JPEGDEC 对象约 17.5KB: usHuffAC[4096] 占 8KB + ucFileBuf 2KB + ucHuffDC 2KB + usUnalignedPixels 4.1KB + 其它 ~1.5KB
  //   (上方 kPngDecoder 的注释里说明了 2026-09-04 为何改用 sizeof 取代硬编码)
  constexpr size_t kJpegDecoder = sizeof(JPEGDEC);
  // PNGIMAGE 实测约 47KB: ucZLIB[32768 + sizeof(inflate_state≈9.3KB)] 占 ~42KB
  //   + ucPalette 1KB + ucPixels 2.5KB + ucFileBuf 2KB + 标量/PNGFILE ~0.5KB。
  //   解码器对象大小与【输出尺寸无关】, 是无 PSRAM(~320KB DRAM)工程解码 PNG 的硬墙 ——
  //   剩余堆不足时 new PNG() 必失败(-fno-exceptions 下会 std::terminate -> reboot)。
  //   故此处必须按真实尺寸预留, 否则 shrinkFitToHeap 放行后 new PNG() 仍会 OOM。
  //
  // [2026-09-04] 由【硬编码估算】改为【编译期 sizeof】。原因: 实机出现"释放 _prevFb(52KB) 后
  //   仍然 decode PNG alloc failed", 且事先【没有】打印下面的 "skip decode (heap too low)" ——
  //   说明水位检查判定为"放得下"(largest >= 47KB + 2KB), 紧接着的 new PNG() 却失败,
  //   检查与分配不自洽; 唯一解释是 47KB 低估了 sizeof(PNG)。sizeof 在编译期求值、零运行时
  //   开销, 且随解码库版本自动同步, 不会再随手工估算漂移。
  constexpr size_t kPngDecoder  = sizeof(PNG);
  const size_t decoderFixed = isPng ? kPngDecoder : kJpegDecoder;
  constexpr size_t kMargin = 2 * 1024;        // 安全边际(输出缓冲外的零星分配)
  // 【修复 2026-08-13】改用【最大连续空闲块】而非总空闲做尺寸反推。
  //   解码器对象(JPEGDEC 17.5KB)必须先于 tmp(w*h/8)分配, 会吃掉最大的那一块连续内存;
  //   若按总空闲(free≈60KB)算, 会把 tmp 放到 ~20KB, 但最大连续块仅 ~30KB, 解码器占掉 17.5KB 后
  //   剩 ~12KB < 20KB tmp -> new 失败(实测 [ERR][Cover] decode(tmp) alloc failed 20339)。
  //   故以 largest 为基准, 扣掉解码器与边际得到 cap, 让 tmp 与产出相位(tmp+output)都落在剩余连续空间内。
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  // 直写模式: 仅解码器对象需分配(像素直接回调给调用方写帧缓冲), 无需 tmp/output 全帧。
  //   解码器能放进最大连续块即可解全屏, 故直接放行(保持 outW/outH = 请求尺寸)。
  if (direct) {
    if (largest < decoderFixed + kMargin) {  // 连解码器都放不下
      LOG_INF("Cover", "skip decode (heap too low): largest=%u free=%u decoder=%u", (unsigned)largest,
              (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)decoderFixed);
      outW = 0; outH = 0;
    }
    return;
  }
  const long long cap = static_cast<long long>(largest) - static_cast<long long>(decoderFixed) - static_cast<long long>(kMargin);
  if (cap <= 0) {  // 连解码器都放不下
    LOG_INF("Cover", "skip decode (heap too low): largest=%u free=%u decoder=%u", (unsigned)largest,
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)decoderFixed);
    outW = 0; outH = 0;
    return;
  }
  // 产出相位约束: tmp + output 各 w*h/8 => 合计 w*h/4 <= cap -> w*h <= 4*cap
  const long long maxPx = cap * 4;
  const long long wantPx = static_cast<long long>(outW) * outH;
  if (maxPx < 4096) {  // 连 64x64 都放不下解码器对象
    LOG_INF("Cover", "skip decode (heap too low): largest=%u free=%u decoder=%u", (unsigned)largest,
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)decoderFixed);
    outW = 0; outH = 0;
    return;
  }
  if (maxPx < wantPx) {
    const double scale = std::sqrt(static_cast<double>(maxPx) / static_cast<double>(wantPx));
    outW = std::max(64, static_cast<int>(outW * scale));
    outH = std::max(80, static_cast<int>(outH * scale));
  }
  // 复核: 用真实 tmp 公式(含行对齐 ceil)确保 ceil(outW/8)*outH <= cap, 否则继续按比例收紧。
  //   解码相位解码器先占最大块, 余量必须装得下 tmp; 这一步消除取整/对齐误差, 保证 new tmp 一定成功。
  while (true) {
    const size_t tmpRow = (static_cast<size_t>(outW) + 7) / 8;
    const size_t tmpSize = tmpRow * static_cast<size_t>(outH);
    if (tmpSize <= static_cast<size_t>(cap)) break;
    outW = std::max(64, static_cast<int>(outW * 0.9));
    outH = std::max(80, static_cast<int>(outH * 0.9));
  }
  LOG_DBG("Cover", "decode fit shrunk to %dx%d (largest=%u cap=%lld)", outW, outH, (unsigned)largest, (long long)cap);
}

// 【作用】把单个源像素（sx,sy,RGB565）映射到目标位图并阈值成 1bpp。
//        先按 (fw/srcW, fh/srcH) 缩放并加留白偏移得到 (tx,ty)，再算亮度阈值
//        （bit==0=墨/暗，bit==1=白），写入 tmp。
// 【入参】j — 任务上下文；sx/sy — 源像素坐标；rgb — RGB565 像素值。
// 【返回值】无（直接写 j.tmp）。
// 前置声明: plotDirect(直写模式单像素落点, 见其后定义)。
static void plotDirect(Job& j, int tx, int ty, int bit);
// 前置声明: shadePixel(Bayer 兜底量化, 定义在下方 FS 段之后, 被 emitShaded 反向调用)。
static void shadePixel(Job& j, int tx, int ty, int lum);

// ============================================================================
// Floyd–Steinberg 误差扩散抖动器（行流式, 2026-09-03）
// ----------------------------------------------------------------------------
// 【为什么换掉 Bayer】8x8 有序抖动的阈值只跟坐标有关、跟图像内容无关, 输出必然带 8x8 周期
//   网纹; 暗场(休眠壁纸的咖啡馆夜景)里网纹与人脸细节同频段, 观感是"脏 + 糊"。FS 把量化误差
//   按 7/3/5/1 权重推给右/左下/下/右下四个邻居, 输出图案【随图像内容自适应】, 暗部能长出
//   连续的墨块与渐变, 是 1bpp e-ink 上最接近参考机的方案。
//
// 【难点: JPEG 回调不是"整图可随机访问"】无 PSRAM(DRAM ~301KB) 放不下 fitW*fitH 的中间灰度
//   图(全屏 768x552 = 414KB)。故做成【行流式】: 只保留"当前目标行"的亮度累加器 + 两行误差缓冲。
//   可行性依据: 目标行号 ty = offY + sy*fh/srcH, 而 JPEG MCU 块序 / PNG 行序的 sy 单调不减,
//   故 ty 单调不减 —— 行只会被"填满后前进", 不会回头。一旦真的回头(渐进式 JPEG 等非常规块序),
//   degraded 置位, 本帧自动回退 Bayer, 保证不崩、不花屏。
//
// 【内存账(全屏 768 宽)】sum[768]*4B + cnt[768]*2B + 3 行误差 (768+4)*2B*3 + prevBits[768]*1B
//   = 3072 + 1536 + 4632 + 768 = 10008B ≈ 9.8KB, 一次性单块分配(避免多次小分配加剧堆碎片)。
//   [2026-09-22] 由 2 行误差(原 FS 4 邻)增至 3 行误差(Stucki/Sierra 需下两行), 多约 1.5KB 运行时堆;
//   误差核权重表为 constexpr 存 .rodata(flash) —— 零新增静态 DRAM 段, DRAM total 铁律不受影响。
//   直写模式(SleepActivity/ImageViewer)连 tmp(52KB) 都不需要, 加解码器 17.5KB 共约 25KB;
//   实测 largest≈19KB 时不够 —— 故上层在解码前调 display.releasePrevFrameBuffer() 回收 52KB。
// ============================================================================
// 误差扩散核 [2026-09-22] —— 可切换(三选一), 默认 Stucki。
//   动机: 原 FS(Floyd–Steinberg, 4 邻 ÷16) 在平滑暗区/过渡带沿扩散方向拖出"横线条"
//     (权值 7/16 强烈向右推, 下排 3/5/1 左右不对称 -> 方向性纹理, 用户实机可见)。
//   选 Stucki: 下两行权值左右对称、当前行右向偏置 8/42≈0.19 远小于 FS 的 7/16≈0.44
//     -> 各向同性得多, 横线条显著削弱(离线对照已验证: 天空平滑区条纹明显减少)。
//   贡献公式: 每邻居 += (e * num) / kFsDenom。kFsDenom 为编译期常数, 编译器把"除常数"
//     优化为 乘+移位(Xtensa 无硬件除法器, 运行时无除法指令)。
//   缓冲偏移: 列 x 的"流入误差"存于 index x+2, 故允许 dx ∈ [-2,+2](缓冲宽 w+4)。
//   dx 仅在 dy==0(当前行水平邻居)时按行进方向镜像; 下方两行无论扫描方向都尚未处理, 不镜像。
//   切换: 改下面 #define(默认走 #else 的 Stucki)。
// #define FS_KERNEL_FS 1        // 原始 Floyd–Steinberg(4 邻 ÷16, 1 行下方)
// #define FS_KERNEL_SIERRA 1    // Sierra(10 邻 ÷32, 2 行下方; 比 Stucki 略锐)
struct FsTap { int8_t dx; int8_t dy; int8_t num; };  // {水平偏移, 行偏移, 分子}; 分母见 kFsDenom
#if defined(FS_KERNEL_FS)
constexpr FsTap kFsTaps[] = {
  { 1, 0, 7}, {-1, 1, 3}, {0, 1, 5}, {1, 1, 1},
};
constexpr int kFsTapsCount = (int)(sizeof(kFsTaps) / sizeof(FsTap));
constexpr int kFsDenom = 16;
#elif defined(FS_KERNEL_SIERRA)
constexpr FsTap kFsTaps[] = {          // 当前行 5/3; 下 2/4/5/4/2; 下二行 2/3/2
  { 1, 0, 5}, { 2, 0, 3},
  {-2, 1, 2}, {-1, 1, 4}, {0, 1, 5}, {1, 1, 4}, {2, 1, 2},
  {-1, 2, 2}, {0, 2, 3}, {1, 2, 2},
};
constexpr int kFsTapsCount = (int)(sizeof(kFsTaps) / sizeof(FsTap));
constexpr int kFsDenom = 32;
#else
constexpr FsTap kFsTaps[] = {          // Stucki(默认): 当前行 8/4; 下 2/4/8/4/2; 下二行 1/2/4/2/1
  { 1, 0, 8}, { 2, 0, 4},
  {-2, 1, 2}, {-1, 1, 4}, {0, 1, 8}, {1, 1, 4}, {2, 1, 2},
  {-2, 2, 1}, {-1, 2, 2}, {0, 2, 4}, {1, 2, 2}, {2, 2, 1},
};
constexpr int kFsTapsCount = (int)(sizeof(kFsTaps) / sizeof(FsTap));
constexpr int kFsDenom = 42;
#endif
// ============================================================================
struct FsDither {
  int w = 0;                 // 目标行宽(== Job.fitW)
  uint32_t* sum = nullptr;   // [w]   当前目标行每列的亮度和(下采样时多源像素求均值)
  uint16_t* cnt = nullptr;   // [w]   每列命中计数; 0 = letterbox 留白(按纯白处理且不扩散误差)
  int16_t* cur = nullptr;    // [w+4] 当前行误差缓冲, 索引 = px+2(px=0 时索引 2; 索引 0/1 左哨兵, 右哨兵 2 个)
  int16_t* nxt = nullptr;    // [w+4] 下一行(dy=+1)误差累积缓冲
  int16_t* nxt2 = nullptr;   // [w+4] [2026-09-22] 下二行(dy=+2)误差累积缓冲(Stucki/Sierra 需下两行)
  uint8_t* block = nullptr;  // 一次性分配的整块内存(上面指针都切自它), 只 free 这块
  uint8_t* prevBits = nullptr;  // [w] [2026-09-21] 上一已输出行每列 bit(1=白/0=墨), 供上采样跳行整行复制
  int curY = 0;              // 当前正在累积的目标行号
  bool started = false;      // 是否已进入首行(决定 curY 初值)
  bool degraded = false;     // 检测到目标行回退 -> 非光栅序, 本帧降级为 Bayer
  bool reverse = false;      // [2026-09-20] serpentine 蛇形扫描: 偶数行左->右, 奇数行右->左(权重镜像)。
                             // 消除单向 FS 的"蠕虫纹/孤立黑点成串"——误差不再总往同一侧堆积。
  uint32_t feed = 0;         // 喂狗计数器(累积阶段是纯 CPU 长循环, 不经过上层 plot 回调)
};

// 作用: 分配并清零 FS 抖动器的全部缓冲(单块分配, 减少碎片)。失败返回 false, 由调用方回退 Bayer。
// 入参: d —— 抖动器(输出); w —— 目标行宽(Job.fitW)。
// 返回值: true=可用(可走 FS); false=堆不足(绝不 OOM, 上层回退有序抖动)。
static bool fsInit(FsDither& d, int w) {
  if (w <= 0) return false;
  const size_t nSum = static_cast<size_t>(w) * sizeof(uint32_t);
  const size_t nCnt = static_cast<size_t>(w) * sizeof(uint16_t);
  const size_t nErr = static_cast<size_t>(w + 4) * sizeof(int16_t);  // [2026-09-22] 宽 w+4(左右各 2 哨兵, 允许 dx∈[-2,+2])
  const size_t nPrev = static_cast<size_t>(w);  // [2026-09-21] 每列 1 字节 bit, 供跳行复制
  // 单块布局: [sum][cnt][cur][nxt][nxt2][prevBits]。malloc 至少 4 字节对齐; nSum 是 4 的倍数、nCnt 是 2 的倍数,
  //   故 sum(需 4 对齐)/cnt·cur·nxt·nxt2·prevBits(需 1 对齐) 全部自然对齐, 无需额外 padding。
  const size_t total = nSum + nCnt + nErr * 3 + nPrev;
  d.block = new (std::nothrow) uint8_t[total];
  if (!d.block) return false;
  memset(d.block, 0, total);  // 全清零: 累加器=0、误差=0
  uint8_t* p = d.block;
  d.sum = reinterpret_cast<uint32_t*>(p); p += nSum;
  d.cnt = reinterpret_cast<uint16_t*>(p); p += nCnt;
  d.cur = reinterpret_cast<int16_t*>(p);  p += nErr;
  d.nxt = reinterpret_cast<int16_t*>(p);  p += nErr;
  d.nxt2 = reinterpret_cast<int16_t*>(p); p += nErr;  // [2026-09-22] 下二行误差缓冲(Stucki/Sierra 需下两行)
  d.prevBits = p;
  memset(d.prevBits, 0xFF, nPrev);  // 初始全白(bit=1): 首行若为跳行, 复制白色不引入黑边
  d.w = w; d.curY = 0; d.started = false; d.degraded = false; d.reverse = false; d.feed = 0;
  return true;
}

// 作用: 释放 FS 抖动器占用的整块内存并把指针复位(可重复调用)。
// 入参/返回值: d —— 抖动器(输入输出); 无返回值。
static void fsFree(FsDither& d) {
  delete[] d.block;
  d.block = nullptr; d.sum = nullptr; d.cnt = nullptr; d.cur = nullptr; d.nxt = nullptr; d.nxt2 = nullptr;
  d.prevBits = nullptr;
  d.w = 0; d.started = false;
}

// 作用: 把一个【已经量化好的 bit】落点 —— 直写模式交 plotDirect, 否则写 tmp 位图。
//       抽出这一层是为了让 Bayer 路径与 FS 路径共用同一套"坐标 -> 存储"的落点逻辑。
// 入参: j —— 任务上下文; tx/ty —— 贴合盒坐标; bit —— 0=墨(黑), 1=白。
// 返回值: 无。
static void emitPixel(Job& j, int tx, int ty, int bit) {
  if (tx < 0 || tx >= j.fitW || ty < 0 || ty >= j.fitH) return;
  if (j.direct) {
    plotDirect(j, tx, ty, bit);
    return;
  }
  const int byteIndex = ty * j.tmpRowBytes + (tx >> 3);
  const uint8_t mask = static_cast<uint8_t>(1u << (7 - (tx & 7)));
  if (bit == 0) {
    j.tmp[byteIndex] |= mask;  // 墨：置 0
  } else {
    j.tmp[byteIndex] &= static_cast<uint8_t>(~mask);  // 白：置 1
  }
}

// 作用: 把"当前累积的目标行"做抖动量化并整行输出, 然后滚动到下一行(三缓冲滚动、清零累加器)。
//       误差核由 kFsTaps/kFsDenom(编译期 constexpr, 默认 Stucki)决定 —— 见文件顶部"误差扩散核"注释。
//       [2026-09-20] serpentine 蛇形扫描: 偶数行左->右、奇数行右->左(权重按行进方向镜像),
//       误差不再总往同一侧堆积, 消除单向 FS 在中间调产生的"蠕虫纹/孤立黑点成串"。
//       [2026-09-21] 上采样空隙修复: cover 模式允许放大(fw>srcW 或 fh>srcH), 此时映射步长>1,
//       部分目标列/行【收不到任何源像素】(cnt==0)。旧行为把 cnt==0 一律当 letterbox 给白,
//       放大轴上每隔 ~step-1 列/行就出一条白线 -> 整屏规则网格(实测 480x800→552x920 丢 ~23% 像素)。
//       现按映射范围区分: 列在 [offX,offX+fw) 且行在 [offY,offY+fh) 内 = 上采样空隙, 复制最近邻
//       (列空隙复制本行已输出的相邻列 bit; 整行无源=跳行, 整行复制上一行 prevBits);
//       范围外 = 真 letterbox 留白, 保持白色。空隙像素无源亮度, 不参与误差扩散(相邻误差自然丢弃)。
//       用算术右移代替除法: Xtensa 无硬件除法器, 全屏 42 万像素 × 4 次除法会白白多花数百毫秒。
// 入参: j —— 任务上下文(用到 j.fs / j.fitW / j.offX,j.fw,j.offY,j.fh / 落点通道)。
// 返回值: 无。
static void fsFlushRow(Job& j) {
  FsDither& d = *j.fs;
  const int y = d.curY;
  const int w = d.w;
  const bool rev = d.reverse;  // 本行扫描方向(false=左->右, true=右->左)
  const int imgX0 = j.offX;
  const int imgX1 = j.offX + j.fw;                       // 图像列映射范围(cover 下可超出贴合盒)
  const bool rowInImage = (y >= j.offY && y < j.offY + j.fh);  // 本行是否落在图像行映射范围内
  // 作用: 统一落点 —— 输出 bit 的同时记入 prevBits, 供后续跳行/空隙复制。
  auto put = [&](int x, int bit) {
    emitPixel(j, x, y, bit);
    if (d.prevBits) d.prevBits[x] = static_cast<uint8_t>(bit);
  };

  // 预扫描: 本行是否收到过任何源像素(决定整行空白的语义是"跳行"还是"letterbox")。
  bool anyValid = false;
  for (int x = 0; x < w; ++x) {
    if (d.cnt[x] != 0) { anyValid = true; break; }
  }

  if (!anyValid) {
    // 整行无源像素: 图像范围内 = 上采样跳行 -> 整行复制上一行; 范围外 = letterbox -> 整行白。
    for (int x = 0; x < w; ++x) {
      const bool colInImage = (x >= imgX0 && x < imgX1);
      put(x, (colInImage && rowInImage && d.prevBits) ? d.prevBits[x] : 1);
    }
  } else {
    int lastBit = 1;  // 行进方向上最近一个已输出的源列 bit; 首个图像列必有效(见下), 不会用于图像空隙
    for (int i = 0; i < w; ++i) {
      const int x = rev ? (w - 1 - i) : i;  // 蛇形: 反向行从右端往左遍历
      const uint16_t c = d.cnt[x];
      if (c == 0) {
        const bool colInImage = (x >= imgX0 && x < imgX1);
        // 图像范围外 = letterbox 给白; 范围内 = 上采样空隙列, 复制最近已输出列(标准最近邻放大)。
        put(x, colInImage ? lastBit : 1);
        continue;
      }
      int lum = static_cast<int>(d.sum[x] / c) + d.cur[x + 2];  // 源像素均值 + 上游累积误差(缓冲中心偏移 +2)
      if (lum < 0) lum = 0;
      else if (lum > 255) lum = 255;
      const int newLum = (lum < 128) ? 0 : 255;                 // 1bpp 量化
      const int e = lum - newLum;                               // 量化误差(-255..255)
      const int bit = (newLum == 0) ? 0 : 1;
      put(x, bit);
      lastBit = bit;
      // 按 kFsTaps 误差核遍历分发量化误差(编译期 constexpr, 默认 Stucki; 见文件顶部核定义注释)。
      //   列缓冲索引 = x+2 + dx(中心偏移 +2, 允许 dx∈[-2,+2]); dy==0 当前行水平邻居按行进方向镜像,
      //   下方两行(dy≥1)尚未处理, 不镜像。贡献 += (e*num)/kFsDenom, 向零截断(Xtensa 无硬件除法,
      //   除常数由编译器优化为 乘+移位)。
      for (int k = 0; k < kFsTapsCount; ++k) {
        const FsTap& t = kFsTaps[k];
        int dx = t.dx;
        if (t.dy == 0 && rev) dx = -dx;   // 当前行水平邻: 蛇形反向时按行进方向镜像
        const int col = x + 2 + dx;       // 目标列缓冲索引(中心偏移 +2)
        const int16_t contrib = static_cast<int16_t>((e * t.num) / kFsDenom);  // 向零截断
        if (t.dy == 0)      d.cur[col]  += contrib;   // 当前行(尚未输出的邻列)
        else if (t.dy == 1) d.nxt[col]  += contrib;   // 下一行(dy=+1)
        else                d.nxt2[col] += contrib;   // 下二行(dy=+2, Stucki/Sierra 需要)
      }
    }
  }
  d.reverse = !rev;  // 下一行换方向(蛇形)
  // 三缓冲滚动: cur -> nxt -> nxt2 -> cur(清零后复用为下二行缓冲)。
  //   原当前行(已消费完)清零, 作为新的 nxt2 供后续两行累积误差 —— 避免每行列再 malloc。
  int16_t* t = d.cur; d.cur = d.nxt; d.nxt = d.nxt2; d.nxt2 = t;
  const size_t nErr = static_cast<size_t>(w + 4) * sizeof(int16_t);
  memset(d.nxt2, 0, nErr);
  memset(d.sum, 0, static_cast<size_t>(w) * sizeof(uint32_t));
  memset(d.cnt, 0, static_cast<size_t>(w) * sizeof(uint16_t));
}

// 作用: 把一个源像素的亮度按目标坐标累加进"当前目标行"; 目标行前进时先把旧行 flush 掉。
// 入参: j —— 任务上下文; tx/ty —— 目标(贴合盒)坐标; lum —— 0..255 亮度。
// 返回值: 无。
static void fsPut(Job& j, int tx, int ty, int lum) {
  FsDither& d = *j.fs;
  // [2026-09-27 防御] ty 理论已由 emitShaded 裁剪到 [0, fitH); 但凡有非预期值(坐标映射/库回调异常)
  //   直接推进 d.curY 会越界 fsFlushRow -> emitPixel -> 写坏 FS 行缓冲或相邻堆 -> CORRUPT HEAP(0xffffffff)。
  //   此处硬钳到合法区间, 越界行直接丢弃(等价于 cover 裁剪), 杜绝任何越界行推进写入。
  if (ty < 0 || ty >= j.fitH) return;
  if (tx < 0 || tx >= j.fitW) return;
  if (!d.started) {
    d.started = true;
    d.curY = ty;
  } else if (ty != d.curY) {
    // 目标行前进(上采/下采都可能跳行): 逐行 flush, 中间被跳过的行天然为空 -> 整行留白。
    while (d.curY < ty) {
      fsFlushRow(j);
      ++d.curY;
    }
  }
  d.sum[tx] += static_cast<uint32_t>(lum);
  d.cnt[tx] = static_cast<uint16_t>(d.cnt[tx] + 1);
  // 累积阶段不经过上层 plot 回调(那里才有喂狗), 长解码循环需在此自行喂狗防 TWDT(5s)。
  if ((++d.feed & 0xFFF) == 0) resetTaskWatchdogIfSubscribed();
}

// 作用: 解码结束时收尾 —— flush 最后一条累积行并释放抖动器。
//       未被任何源像素命中的尾部行(letterbox 下留白)无需输出: 非直写模式 tmp 已 memset 全白,
//       直写模式调用方已 clearScreen() 清白。
// 入参: j —— 任务上下文。
// 返回值: 无。
static void fsFinish(Job& j) {
  FsDither& d = *j.fs;
  if (d.started) fsFlushRow(j);
}

// 作用: 为本次解码装配 FS 抖动器。
//       【调用时机铁律】必须放在【解码器对象 new 之后】——解码器(JPEG 17.5KB / PNG 47KB)是最大
//       单块分配, 若先拿走 7.5KB 的 FS 缓冲, 解码器可能因此分不到连续空间而失败(见 shrinkFitToHeap
//       里的同类教训)。故本函数在解码器 + tmp 都就位后才申请, 失败也只是回退 Bayer, 不影响解码。
// 入参: job —— 任务上下文(成功后 job.fs 指向 d); d —— 栈上的抖动器对象; tag —— 日志标签。
// 返回值: 无。
static void fsArm(Job& job, FsDither& d, const char* tag) {
  if (fsInit(d, job.fitW)) {
    job.fs = &d;
    LOG_INF("Cover", "%s: FS dither armed (%dx%d, ~%uB, largest=%u)", tag, job.fitW, job.fitH,
            (unsigned)(job.fitW * 7 + (job.fitW + 2) * 4),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  } else {
    LOG_INF("Cover", "%s: FS dither unavailable (w=%d) -> Bayer fallback", tag, job.fitW);
  }
}

// 作用: 抖动落点【总入口】—— 照片 halftone 模式直接走聚集网点; 否则 FS 可用且尚未降级时走
//       误差扩散, 再不行回退 8x8 Bayer 有序抖动。一旦检测到目标行回退(ty < curY, 说明解码回调
//       不是光栅序), 立即置 degraded 并当场用有序抖动输出该像素, 保证【没有一个像素丢失】。
// 入参: j —— 任务上下文; tx/ty —— 目标坐标; lum —— 0..255 亮度。
// 返回值: 无。
static void emitShaded(Job& j, int tx, int ty, int lum) {
  // [2026-09-20] 贴合盒外像素直接丢弃(cover 裁剪模式下 offX/offY 为负、fw/fh 大于盒, 必有超界像素)。
  //   FS 路径的 fsPut 对 tx/ty 无边界检查(d.sum[tx] 直接下标), 超界会写坏堆 —— 必须在此拦截;
  //   被裁掉的像素既不落点也不扩散误差, 恰好等价于"源图居中裁剪窗口"。
  //   contain 模式下 tx/ty 天然在盒内, 此检查无副作用。
  if (tx < 0 || tx >= j.fitW || ty < 0 || ty >= j.fitH) return;
  // [2026-09-16] 照片 halftone 模式: 不进 FS(行流误差扩散会把墨量重新打散成孤立散点),
  //   直接走 shadePixel 的聚集网点矩阵; job.fs 此时也不会装配(见 decode 处的 fsArm 条件)。
  if (j.halftone) {
    shadePixel(j, tx, ty, lum);
    return;
  }
  FsDither* d = j.fs;
  if (d && !d->degraded) {
    if (d->started && ty < d->curY) {
      d->degraded = true;   // 非光栅序: 本帧改走 Bayer(阈值只依赖坐标, 与像素到达顺序无关)
    } else {
      fsPut(j, tx, ty, lum);
      return;
    }
  }
  shadePixel(j, tx, ty, lum);
}

// 作用: 把【已算好的亮度 lum(0..255)】按目标坐标 (tx,ty) 做有序抖动阈值成 1bpp 并落点。
//       由 plotPixel(RGB565->lum) 与 plotGray(灰度直出) 共用, 避免抖动/落点逻辑重复。
//       矩阵按 Job.halftone 二选一: 聚集网点(照片, 印刷质感) / Bayer(兜底, 细网纹)。
// 入参: j —— 任务上下文(含 fitW/fitH/tmpRowBytes/tmp/direct/plot/halftone); tx/ty —— 目标(贴合盒)
//       坐标; lum —— 0..255 亮度(0=黑, 255=白)。
// 返回值: 无; 直接写 j.tmp(非直写) 或经 j.plot 直写帧缓冲(直写模式)。
static void shadePixel(Job& j, int tx, int ty, int lum) {
  if (tx < 0 || tx >= j.fitW || ty < 0 || ty >= j.fitH) return;
  // [2026-09-03] 原硬阈值 (lum<128) 会把暗背景整片切成墨黑(细节全丢, 休眠壁纸糊成一团黑)。
  //   改为 8x8 有序抖动: 阈值矩阵值 0..63 线性展开到 2..254, 按目标像素坐标 (tx,ty) 周期取值;
  //   中间调按亮度比例落墨 -> 视觉平均成灰。纯黑(lum=0)必小于阈值仍为墨; 纯白(lum=255)必大于
  //   最大阈值 254 仍为白, 两个极值不受影响, 整体对比不漂移。
  //   [2026-09-03 二次迭代] 首选方案已改为 Floyd–Steinberg(见 emitShaded/fsPut), 本函数降级为
  //   【兜底路径】: FS 缓冲分配失败(堆不足)或解码回调非光栅序时启用。它的优点是与像素到达顺序
  //   无关、零额外 RAM, 故作为保底永远不会让功能退化。
  //   [2026-09-16 三次迭代] 照片路径新增聚集网点矩阵 kCluster8x8(Job.halftone): 墨量聚成实心
  //   点团而非孤立散点, 抵消 e-ink 1px 散点物理偏淡 + 光学弥散导致的"满面灰网"(见矩阵处注释)。
  const int threshold = (j.halftone ? kCluster8x8[(ty & 7) * 8 + (tx & 7)]
                                    : kBayer8x8[(ty & 7) * 8 + (tx & 7)]) * 4 + 2;  // 2..254
  const int bit = (lum < threshold) ? 0 : 1;    // 0 = ink（墨/黑）

  // 落点(直写 plotDirect / 写 tmp)统一走 emitPixel, 与 FS 路径共用。
  emitPixel(j, tx, ty, bit);
}

// 作用: RGB565 -> 8bit 亮度(BT.601 近似)。plotPixel(直喂)与 jpegDraw(行组重组)共用同一公式,
//       保证两条路径的灰度换算逐位一致(重组路径存"未过 LUT 的原始亮度", gammaLut 由 plotGray
//       统一应用 —— 与 plotPixel 内"LUT 应用在 rgb->lum 之后"完全等价)。
// 入参: rgb —— RGB565 像素值。
// 返回值: 0..255 亮度。
static inline int rgb565ToLum(uint16_t rgb) {
  const uint8_t r5 = (rgb >> 11) & 0x1F;
  const uint8_t g6 = (rgb >> 5) & 0x3F;
  const uint8_t b5 = rgb & 0x1F;
  const int R = (r5 * 255) >> 5;
  const int G = (g6 * 255) >> 6;
  const int B = (b5 * 255) >> 5;
  return (R * 77 + G * 150 + B * 29) >> 8;  // 0..255
}

// 作用: 把单个源像素（sx,sy,RGB565）经整数缩放+留白映射到目标坐标, 转亮度后交 shadePixel 抖动落点。
// 入参/返回值: 见 shadePixel; rgb 为 RGB565 像素值。
void plotPixel(Job& j, int sx, int sy, uint16_t rgb) {
  if (sx < 0 || sx >= j.srcW || sy < 0 || sy >= j.srcH) return;

  int lum = rgb565ToLum(rgb);              // 作用: RGB565 -> 8bit 亮度(见上)
  if (j.gammaLut) lum = j.gammaLut[lum];  // [2026-09-16] 照片路径 gamma 加深(封面/壁纸不传, 恒等)
  // [2026-09-21 修复] 源像素 -> 目标【覆盖矩形】[tx0,tx1)x[ty0,ty1) 逐点发射。
  //   旧行为只投 (tx0,ty0) 一点(正向散射): 放大(步长>1, cover 模式/小图 contain 放大)时部分
  //   目标列/行收不到任何源像素 -> 白线网格(实测 480->552 空隙列 x=7,15,22,30..., 与真机
  //   帧缓冲逐位吻合); 矩形填充数学上保证满覆盖 —— 放大时相邻源矩形无缝拼接(宽 1..2),
  //   下采样时宽 0..1。下采样宽 0(相邻源同落一列)退回投 (tx0,ty0) 一点, 与旧行为
  //   【逐像素一致】: contain 下采样路径(封面/壁纸)零回归, 多源同列仍经 fsPut 的 sum/cnt
  //   累加求均值(原抗锯齿行为保留)。
  const int tx0 = j.offX + static_cast<int>(static_cast<long long>(sx) * j.fw / j.srcW);
  const int tx1 = j.offX + static_cast<int>(static_cast<long long>(sx + 1) * j.fw / j.srcW);
  const int ty0 = j.offY + static_cast<int>(static_cast<long long>(sy) * j.fh / j.srcH);
  const int ty1 = j.offY + static_cast<int>(static_cast<long long>(sy + 1) * j.fh / j.srcH);
  const int txEnd = (tx1 > tx0) ? tx1 : (tx0 + 1);  // 空矩形(下采样)退回旧行为
  // [发射顺序铁律] FS 行流式要求目标行号严格前进: 若逐源像素发射【整个】矩形, 本像素矩形碰过
  //   ty0+1 行后, 下一源像素的首行 ty0 会回退(FS 判非光栅序 -> degraded, 离线实测 ty=7 在
  //   curY=8 之后到达)。故 FS 激活时只发射矩形【首行】ty0 —— 跨多行的放大重复行交由
  //   fsFlushRow 的 prevBits 整行复制(最近邻重复, 语义恰为同一源行); FS 不可用/降级/halftone
  //   时才整矩形发射(有序抖动无行序约束, 且必须整矩形才无空隙)。列方向无行序约束, 恒整段发射。
  if (j.fs && !j.fs->degraded && !j.halftone) {
    for (int tx = tx0; tx < txEnd; ++tx) emitShaded(j, tx, ty0, lum);
  } else {
    const int tyEnd = (ty1 > ty0) ? ty1 : (ty0 + 1);
    for (int ty = ty0; ty < tyEnd; ++ty)
      for (int tx = tx0; tx < txEnd; ++tx)
        emitShaded(j, tx, ty, lum);  // FS 误差扩散优先, 不可用时自动回退 Bayer(见 emitShaded)
  }
}

// 作用: 灰度解码(EIGHT_BIT_GRAYSCALE 路径)的直出落点 —— 解码库已把彩色图转成 8bit 亮度,
//       跳过 RGB565->lum 转换, 直接缩放后交 shadePixel。用于 [2026-09-03] 切换 JPEG 灰度解码后,
//       让渐进式 JPEG(经 jpeg.inl 补丁修复)在 e-ink B/W 屏上正确成像。
// 入参: j —— 任务上下文; sx/sy —— 源像素坐标; lum —— 0..255 亮度(解码库直出)。
// 返回值: 无(直接交 shadePixel)。
static void plotGray(Job& j, int sx, int sy, uint8_t lum) {
  if (sx < 0 || sx >= j.srcW || sy < 0 || sy >= j.srcH) return;
  if (j.gammaLut) lum = j.gammaLut[lum];  // [2026-09-16] 照片路径 gamma 加深(封面/壁纸不传, 恒等)
  // [2026-09-21 修复] 源像素 -> 目标【覆盖矩形】映射(原理与 plotPixel 处注释完全相同):
  //   旧正向散射只投一点, 放大轴上每隔 ~1/(step-1) 列/行出现收不到源的白线(整屏网格);
  //   矩形 [tx0,tx1)x[ty0,ty1) 无缝铺满映射范围, 放大无空隙; 下采样宽 0 退回投 (tx0,ty0),
  //   与旧行为逐像素一致(封面/壁纸 contain 下采样零回归, sum/cnt 均值抗锯齿保留)。
  const int tx0 = j.offX + static_cast<int>(static_cast<long long>(sx) * j.fw / j.srcW);
  const int tx1 = j.offX + static_cast<int>(static_cast<long long>(sx + 1) * j.fw / j.srcW);
  const int ty0 = j.offY + static_cast<int>(static_cast<long long>(sy) * j.fh / j.srcH);
  const int ty1 = j.offY + static_cast<int>(static_cast<long long>(sy + 1) * j.fh / j.srcH);
  const int txEnd = (tx1 > tx0) ? tx1 : (tx0 + 1);  // 空矩形(下采样)退回旧行为
  // [发射顺序铁律] FS 行流式要求目标行号严格前进: 若逐源像素发射【整个】矩形, 本像素矩形碰过
  //   ty0+1 行后, 下一源像素的首行 ty0 会回退(FS 判非光栅序 -> degraded, 离线实测 ty=7 在
  //   curY=8 之后到达)。故 FS 激活时只发射矩形【首行】ty0 —— 跨多行的放大重复行交由
  //   fsFlushRow 的 prevBits 整行复制(最近邻重复, 语义恰为同一源行); FS 不可用/降级/halftone
  //   时才整矩形发射(有序抖动无行序约束, 且必须整矩形才无空隙)。列方向无行序约束, 恒整段发射。
  if (j.fs && !j.fs->degraded && !j.halftone) {
    for (int tx = tx0; tx < txEnd; ++tx) emitShaded(j, tx, ty0, lum);
  } else {
    const int tyEnd = (ty1 > ty0) ? ty1 : (ty0 + 1);
    for (int ty = ty0; ty < tyEnd; ++ty)
      for (int tx = tx0; tx < txEnd; ++tx)
        emitShaded(j, tx, ty, lum);  // FS 误差扩散优先, 不可用时自动回退 Bayer(见 emitShaded)
  }
}

// 作用: 直写模式(Route A)下的单像素落点。
//   把 tmp 空间坐标 (tx,ty) 按 rotate90CCW/invert 换算成【输出图】坐标 (ox,oy), 再经 j.plot 交给
//   调用方(其负责居中偏移 + GfxRenderer::drawPixel)。坐标映射与 produceOutput 完全一致, 保证
//   直写结果与旧 tmp->outBmp->drawPixel 路径像素级相同。
// 入参: j —— 任务上下文(含 fitW/fitH/rotate90CCW/invert/plot); tx/ty —— tmp 空间坐标; bit —— 0=墨。
// 返回值: 无(直接回调 j.plot)。
static void plotDirect(Job& j, int tx, int ty, int bit) {
  int ox = tx, oy = ty;
  if (j.rotate90CCW) {  // -90° CCW: (sx,sy) -> (fitH-1-sy, sx)
    ox = j.fitH - 1 - ty;
    oy = tx;
  }
  int bb = j.invert ? (1 - bit) : bit;  // invert 翻转每 bit
  j.plot(ox, oy, bb == 0 /*ink=黑*/);
}

// [2026-09-21] 行组重组缓冲上限: 真实照片(如 1280 宽、块高 16 -> 1280*16=20KB)远超旧 16KB
//   死值 -> 缓冲从未分配 -> 横向分块直喂 -> FS 因 ty 回退降级为 Bayer 有序抖动(即用户看到的
//   "黑色噪点/模糊")。实测把上限抬到 48KB 即可让常见手机原图(≤3000 宽, 3000*16=48KB)成功重组、
//   FS 真正生效(离线复现 degraded 1->0, 落墨率 43.9%->44.7% 与实机 44.9% 吻合)。
//   超出 48KB 的特宽图(如 4000 宽)不重组, 直喂回调: plotGray 矩形填充仍保证无空隙, 仅抖动纹理
//   退化为 Bayer(与修复前持平, 不更差); 该路径后续可由 JPEG 降采样解码(#81)彻底解决。
constexpr size_t kMaxGrpBuf = 48 * 1024;

// 作用: 把 grp 缓冲中攒齐的一个 MCU 行组按【整行光栅序】喂给 plotGray, 然后复位组状态。
//       FS 误差扩散要求目标行在前进前集齐全部列 —— 行组到齐右缘后才整组喂出即满足。
//       解码收尾(fsFinish 前)再调用一次, 补喂因解码提前结束而未到右缘的最后一组。
// 入参: j —— 任务上下文(用到 j.grp/j.grpY0/j.grpH/j.srcW)。
// 返回值: 无。
static void grpFlush(Job& j) {
  if (!j.grp || j.grpY0 < 0) return;
  for (int y = 0; y < j.grpH; ++y) {
    const int sy = j.grpY0 + y;
    for (int x = 0; x < j.srcW; ++x) {
      plotGray(j, x, sy, j.grp[static_cast<size_t>(y) * j.srcW + x]);
    }
  }
  j.grpY0 = -1;  // 组已喂出; 下一个块的 y0 会重新登记
}

// JPEG 解码回调：块位于 (pDraw->x, pDraw->y)，尺寸 iWidth x iHeight。
//   pDraw->iBpp / pDraw->pPixels 含义随【像素类型】变化：
//     • RGB565(默认, iBpp=16)：pPixels 为 uint16_t*，每像素 RGB565。
//     • EIGHT_BIT_GRAYSCALE(iBpp=8)：pPixels 为 uint8_t*，每像素 0..255 亮度。
//   两种像素类型统一先折算成 0..255 亮度, 再走同一套"行组重组 -> plotGray"落点管线
//   (iBpp=16 时经 rgb565ToLum 转亮度, gammaLut 由 plotGray 统一应用, 与 plotPixel 内
//   "LUT 应用在 rgb->lum 之后"逐位等价)。
//   [2026-09-21 关键修复一] JPEGDEC 把每个 MCU 行【横向分块】回调(实测: 480 宽灰度图 RGB565 模式
//   = 256+224 两块, 4:2:0 彩色图 RGB565 模式 = 128x3+96 四块)。逐块直喂时, 左块把 FS 当前目标行
//   推进并 flush 后, 同组右块的 ty 回退 -> emitShaded 判定"非光栅序"置 degraded, 整帧降级 Bayer
//   散射(离线复现实测 degraded=1) + 放大散射空隙 = 满屏白网格(用户反馈的"一堆四方块")。
//   修复: 先把同组各块折算亮度攒进 Job.grp, 该组右缘到齐(x0+bw>=srcW)后按【整行光栅序】经
//   grpFlush 喂出 —— FS 全程不降级、空隙填充逻辑恢复生效。整宽单块(窄图)/组缓冲申请失败/
//   超出 kMaxGrpBuf 上限时退回直喂, 空隙由 plotGray/plotPixel 的矩形填充兜底(无白线,
//   仅抖动纹理可能退化为 Bayer)。
int jpegDraw(JPEGDRAW* pDraw) {
  Job* j = s_job;
  if (!j) return 0;
  ++s_dbgDrawCalls;  // [DIAG 2026-09-07] 每收到一个 MCU/行块回调 +1（像素已解码）
  const int x0 = pDraw->x;
  const int y0 = pDraw->y;
  const int bw = pDraw->iWidth;
  const int bh = pDraw->iHeight;
  const bool isGray = (pDraw->iBpp == 8);
  const uint8_t* p8 = isGray ? reinterpret_cast<const uint8_t*>(pDraw->pPixels) : nullptr;
  int idx = 0;
  // 首个【分块】回调(块宽 < 图宽)时才申请行组缓冲; 整宽单块(窄图)不申请零开销。
  if (!j->grp && bw < j->srcW) {
    const size_t need = static_cast<size_t>(j->srcW) * static_cast<size_t>(bh);
    if (need <= kMaxGrpBuf) {
      j->grp = new (std::nothrow) uint8_t[need];
      // [2026-09-27 修复] grp 仅要求 flush 前整组列[0,srcW)都被各块写过; 这里 memset 0 作防御,
      // 防止任何未写列被 grpFlush 误喂成脏灰度。
      if (j->grp) { memset(j->grp, 0, need); j->grpH = bh; j->grpY0 = y0; }
    }
  }
  // 作用: 逐像素折算 0..255 亮度(iBpp=8 直出 / iBpp=16 经 rgb565ToLum), 供重组/直喂共用。
  auto lumAt = [&](int k) -> int {
    return isGray ? p8[k] : rgb565ToLum(pDraw->pPixels[k]);
  };
  if (j->grp) {
    // 重组模式: 块像素(折算亮度)拷入行组缓冲。
    if (j->grpY0 != y0) {  // 新行组: 旧行组若未到右缘(防御)先补喂, 再登记新组
      if (j->grpY0 >= 0) grpFlush(*j);
      j->grpY0 = y0;
    }
    // [2026-09-27 加固] 跨行组时若本块高度超过已分配 grp 高度, 重分配更大缓冲(旧组已在上面
    //   的 grpFlush 输出, 内容可丢弃, 直接重建); 确保缓冲恒能容纳当前行组高度, 彻底杜绝高度
    //   不匹配导致的写越界(纵深防御; 下方 yb=min(bh,grpH) 钳制为第二道, 即便分配失败也只丢超界
    //   行而不越界)。JPEGDEC 通常逐 MCU 行等高, 此分支极少触发, 但有些图末组更短/异常排列会打破假设。
    if (bh > j->grpH) {
      const size_t need2 = static_cast<size_t>(j->srcW) * static_cast<size_t>(bh);
      if (need2 <= kMaxGrpBuf) {
        uint8_t* ng = new (std::nothrow) uint8_t[need2];
        if (ng) { memset(ng, 0, need2); delete[] j->grp; j->grp = ng; j->grpH = bh; j->grpY0 = y0; }
      }
      // need2 超限或分配失败 -> 保留旧(更小)缓冲, 下方 yb 钳制兜底
    }
    if (bh < j->grpH) j->grpH = bh;  // 末组被裁到不足整 MCU 高时取小(防读越界)
    // [2026-09-27 修复] JPEGDEC 末列块按 MCU 对齐可能给超宽块(x0+bw>srcW); 且后续行组块高可能
    // 超过首块(缓冲只按首块 bh 分配)。旧代码直接 dst[x]=... 会把越界列写穿 grp 缓冲尾部 → 堆毒化
    // 重启(CORRUPT HEAP: got 0xffffffff)。写入裁到 [0,srcW) 列 与 [0,grpH) 行(超出部分本就被
    // emitShaded/plotGray 裁剪丢弃), 但【必须消费掉全部源像素】以保持 lumAt 索引与 pDraw->pPixels 同步。
    const int xb = (x0 < j->srcW) ? ((x0 + bw > j->srcW) ? (j->srcW - x0) : bw) : 0;  // 有效列数(≤bw)
    const int yb = (bh > j->grpH) ? j->grpH : bh;  // 有效行数(≤已分配高度)
    for (int y = 0; y < bh; ++y) {
      if (y < yb) {  // 仅已分配高度内的行写入 grp
        uint8_t* dst = j->grp + static_cast<size_t>(y) * j->srcW + x0;
        for (int x = 0; x < xb; ++x) dst[x] = static_cast<uint8_t>(lumAt(idx++));
        for (int x = xb; x < bw; ++x) (void)lumAt(idx++);  // 裁掉的越界列仍要消费
      } else {
        for (int x = 0; x < bw; ++x) (void)lumAt(idx++);   // 超分配高度的行仅消费
      }
    }
    if (x0 + xb >= j->srcW) grpFlush(*j);  // 右缘到齐(用裁后有效宽判定): 整行组按光栅序喂出
  } else {
    // 直喂(整宽单块 / 组缓冲不可用): 与旧行为一致(iBpp=8 -> plotGray / iBpp=16 -> plotPixel)。
    for (int y = 0; y < bh; ++y) {
      const int sy = y0 + y;
      for (int x = 0; x < bw; ++x) {
        const int lum = lumAt(idx++);
        if (isGray) plotGray(*j, x0 + x, sy, static_cast<uint8_t>(lum));
        else plotPixel(*j, x0 + x, sy, pDraw->pPixels[idx - 1]);
      }
    }
  }
  return 1;
}

// PNG 解码回调：pDraw->pPixels 为原生格式，逐行回调（行号 pDraw->y）。
// 用 png->getLineAsRGB565 把当前行转成 RGB565，再逐像素写入目标。
int pngDraw(PNGDRAW* pDraw) {
  Job* j = s_job;
  if (!j || !j->png) return 0;
  // 作用: PNG::getLineAsRGB565(pDraw, pPixels, endian, bkgd)
  //       把当前回调行的原生像素转成 RGB565 写入 lineBuf（长度 = 行宽）。
  std::vector<uint16_t> lineBuf(pDraw->iWidth);
  j->png->getLineAsRGB565(pDraw, lineBuf.data(), PNG_RGB565_LITTLE_ENDIAN, 0);
  const int y = pDraw->y;
  for (int x = 0; x < pDraw->iWidth; ++x) {
    plotPixel(*j, x, y, lineBuf[x]);
  }
  return 1;
}

// 【作用】把 fitW x fitH 的未旋转 1bpp 位图（tmp）按 rotate/invert 产出最终 outBmp。
//        旋转 -90° CCW 映射：(sx,sy) -> (ox=fitH-1-sy, oy=sx)；invert 翻转每 bit。
// 【入参/返回值】见 decodeTo1bpp。
bool produceOutput(Job& j, bool rotate90CCW, bool invert, std::vector<uint8_t>& outBmp, int& outWout,
                   int& outHout) {
  const int outW = rotate90CCW ? j.fitH : j.fitW;
  const int outH = rotate90CCW ? j.fitW : j.fitH;
  const int outRowBytes = (outW + 7) / 8;
  outBmp.assign(static_cast<size_t>(outRowBytes) * outH, 0xFF);  // 默认全白
  const int inRowBytes = j.tmpRowBytes;

  for (int sy = 0; sy < j.fitH; ++sy) {
    for (int sx = 0; sx < j.fitW; ++sx) {
      const uint8_t srcByte = j.tmp[sy * inRowBytes + (sx >> 3)];
      int bit = ((srcByte >> (7 - (sx & 7))) & 1);  // 0=墨
      if (invert) bit = 1 - bit;

      int ox = sx, oy = sy;
      if (rotate90CCW) {
        ox = j.fitH - 1 - sy;
        oy = sx;
      }
      const int byteIndex = oy * outRowBytes + (ox >> 3);
      const uint8_t mask = static_cast<uint8_t>(1u << (7 - (ox & 7)));
      if (bit == 0) {
        outBmp[byteIndex] |= mask;
      } else {
        outBmp[byteIndex] &= static_cast<uint8_t>(~mask);
      }
    }
  }
  outWout = outW;
  outHout = outH;
  return true;
}

}  // namespace

// [2026-09-16] 图片查看器照片解码专用色调 LUT(定义于 CoverImage 命名空间, 供 ImageViewerActivity
//   跨 TU 调用; 与上文匿名命名空间内的抖动/缩放辅助区分开, 避免内部链接导致链接失败)。
//   演进: v1 gamma1.6(配 FS 散点) → v2 gamma1.2+白snap235(配聚集网点) → v3 色阶裁剪(见下)。
// 作用: 返回照片路径专用色调映射 LUT(256 字节静态表, 首次使用构建一次, 运行时零浮点)。
//   [2026-09-17 v3] 聚集网点实机验证失败(用户截图: 整屏 43.5% 墨点、天空区 19% 墨点、
//   满屏规律网格)。根因是"全色调范围都参与抖动": 天空亮度 190~235, 旧白 snap(>=235)
//   拦不住, 仍被撒网点。真机预期效果(商用阅读器)直方图强双峰——绝大多数像素纯黑或
//   纯白, 仅窄过渡带抖动。故本 LUT 改为色阶裁剪:
//     in <= kBlackPoint(50)  → 0   纯黑, 阴影零网点
//     in >= kWhitePoint(200) → 255 纯白, 天空/高光零网点(彻底干净)
//     中间线性拉伸 + 轻度 gamma 1.15(窄带内中间调略加深)
//   配合 FS 误差扩散(halftoneDither=false): 抖动只发生在窄带内, 无规律网格、远看平滑。
//   纯黑(0..15 段经曲线后仍趋近 0)不受影响。
//   仅 ImageViewer 照片解码路径传入; 封面缩略图/休眠壁纸传 nullptr(恒等), 不受影响。
//   kBlackPoint/kWhitePoint/kGamma 可按实机观感微调: 白点越小亮部越干净、
//   但整体对比越硬; 黑点越大阴影越实、暗部细节丢越多。
//   表首次使用时构建一次（静态生命周期），进程内复用。仅 ImageViewer 照片解码路径传入此表。
//   [2026-09-21] gamma 0.85->0.80: 用户实测仍偏暗(玫瑰图落墨 43%), 再提一档中间调亮度;
//   若过亮/发灰可回调 0.85, 过暗可降至 0.75。黑点 40 暂不动。
const uint8_t* getPhotoToneLut() {
  // 照片色调映射 LUT(256 字节), 编译期常量数组存 rodata(flash XIP), 不占 DRAM .bss。
  //   原实现用 lambda + std::pow(非 constexpr) 运行时建表, 表落 .bss; 现改为离线预计算字面量, 等价替换。
  //   公式: in<=kBlackPoint(40)→0 纯黑; in>=kWhitePoint(200)→255 纯白;
  //         中间 (in-40)/160 经 gamma 0.80 拉伸(轻度提亮中间调)。
  //   调参: kBlackPoint/kWhitePoint/kGamma 如需微调, 改这三常数后重跑生成脚本重新导出下表即可。
  static constexpr std::array<uint8_t, 256> kPhotoToneLut = {{
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 8, 11, 13, 16, 18, 21,
    23, 26, 28, 30, 32, 34, 36, 38, 40, 42, 44, 46, 48, 50, 52, 54,
    56, 58, 60, 61, 63, 65, 67, 69, 70, 72, 74, 76, 77, 79, 81, 82,
    84, 86, 87, 89, 91, 92, 94, 96, 97, 99, 101, 102, 104, 105, 107, 109,
    110, 112, 113, 115, 116, 118, 119, 121, 123, 124, 126, 127, 129, 130, 132, 133,
    135, 136, 138, 139, 141, 142, 144, 145, 146, 148, 149, 151, 152, 154, 155, 157,
    158, 159, 161, 162, 164, 165, 167, 168, 169, 171, 172, 174, 175, 176, 178, 179,
    181, 182, 183, 185, 186, 188, 189, 190, 192, 193, 194, 196, 197, 199, 200, 201,
    203, 204, 205, 207, 208, 209, 211, 212, 213, 215, 216, 217, 219, 220, 221, 223,
    224, 225, 227, 228, 229, 230, 232, 233, 234, 236, 237, 238, 240, 241, 242, 243,
    245, 246, 247, 249, 250, 251, 252, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
  }};
  return kPhotoToneLut.data();
}

// 作用: 返回最近一次 JPEG 解码失败的错误码(JPEGDEC::getLastError 枚举值, 见 JPEGDEC.h)。
//       供上层(如 SleepActivity 休眠壁纸)在解码失败时透传根因, 否则只能看到笼统的 "decode failed"。
// 入参: 无。
// 返回值: 最近一次 JPEG 解码的 err 码(0=成功; 1=INVALID_PARAMETER; 2=DECODE_ERROR;
//         3=UNSUPPORTED_FEATURE[渐进式/CMYK/算术编码等 JPEGDEC 不支持]; 4=INVALID_FILE; 5=ERROR_MEMORY)。
// 注意: 该值是进程级最近一次失败, 仅在 ok==false 时读取才有意义。
int getLastJpegError() {
  return g_lastJpegErr;
}

// 作用: 把 JPEGDEC 错误码转成可读字符串, 用于日志诊断。
// 入参: code —— getLastJpegError() 的返回值。
// 返回值: 指向静态字符串字面量的 const char* (无需释放)。
const char* jpegErrorString(int code) {
  switch (code) {
    case 0: return "SUCCESS";
    case 1: return "INVALID_PARAMETER";
    case 2: return "DECODE_ERROR";
    case 3: return "UNSUPPORTED_FEATURE";   // 渐进式/CMYK/算术编码等 JPEGDEC 不支持 -> 需转 baseline JPEG/PNG
    case 4: return "INVALID_FILE";
    case 5: return "ERROR_MEMORY";           // 堆不足 -> 解码器对象 new 失败(见 shrinkFitToHeap)
    default: return "UNKNOWN";
  }
}

// 作用: 返回最近一次 PNG 解码失败的错误码(PNGdec::getLastError 枚举值, 见 PNGdec.h)。
//       与 getLastJpegError() 同款用途: 供 ImageViewerActivity / SleepActivity 等在解码失败时
//       透传根因, 而不是笼统报 "Unsupported or corrupt image"。
// 入参: 无。
// 返回值: 最近一次 PNG 解码的 err 码(0=SUCCESS; 1=INVALID_PARAMETER; 2=DECODE_ERROR;
//         3=MEM_ERROR; 4=NO_BUFFER; 5=UNSUPPORTED_FEATURE; 6=INVALID_FILE; 7=TOO_BIG;
//         8=QUIT_EARLY)。
// 注意: 该值是进程级最近一次失败, 仅在 ok==false 时读取才有意义;
//       解码器对象 new 失败(堆不足)时库内部来不及置 iError, 本模块会显式置为 PNG_MEM_ERROR。
int getLastPngError() {
  return g_lastPngErr;
}

// 作用: 把 PNGdec 错误码转成可读字符串, 用于日志诊断与用户可见的失败提示。
// 入参: code —— getLastPngError() 的返回值。
// 返回值: 指向静态字符串字面量的 const char* (无需释放)。
const char* pngErrorString(int code) {
  switch (code) {
    case 0: return "SUCCESS";
    case 1: return "INVALID_PARAMETER";
    case 2: return "DECODE_ERROR";
    case 3: return "MEM_ERROR";              // 堆不足 -> PNG 解码器对象(~47KB) new 失败
    case 4: return "NO_BUFFER";
    case 5: return "UNSUPPORTED_FEATURE";    // 隔行(Adam7) / 位深>8 等 PNGdec 不支持
    case 6: return "INVALID_FILE";           // 非 PNG / IHDR 长度或 CRC 不对 / 文件被截断
    case 7: return "TOO_BIG";                // 单行字节数超过 PNG_MAX_BUFFERED_PIXELS
    case 8: return "QUIT_EARLY";             // 上层绘制回调返回 0 主动中止
    default: return "UNKNOWN";
  }
}

// 作用: 判断最近一次 PNG 失败是否属于【堆不足】(PNG_MEM_ERROR)。
//       上层(如 ImageViewerActivity)据此决定能否走低堆降级路径 —— 只有堆不足才值得重试
//       (换用 PngToBmpConverter 流式管线); 文件损坏 / 格式不支持重试也没用, 只会白白耗时。
// 入参: 无。
// 返回值: true=本次失败是堆不足; false=其它原因(或最近一次并未失败)。
bool lastPngErrorIsOutOfMemory() {
  return g_lastPngErr == PNG_MEM_ERROR;
}

// —— SD 流式解码回调(PNG/JPEG 共用 HalFile 句柄) ——
// 作用: 解码库的"文件型 open"要求一组回调: open 时建 HalFile 句柄、read/seek 转发到 HalFile、
//       close 时释放。这样解码器从 SD 逐块读取, 不把整文件读进 RAM(省 ~5.6KB,
//       在无 PSRAM 的 ~320KB DRAM 上这点余量常决定 PNG 解码器对象(~47KB)能否实例化)。
// 注意: 回调在解码期间被库同步调用(单渲染任务串行), 用 pFile->fHandle 取 HalFile*, 线程安全。

// [2026-09-27] 损坏 JPEG 容错: 解码"逻辑流"起点偏移(字节)。
//   默认 0 = 从头解码; 若 findEmbeddedJpegStart 探测到前段被截断、真图内嵌于第二枚 SOI,
//   则置为第二枚 SOI 的偏移, 使 JPEGDEC 跳过坏前缀、从内嵌完整 JPEG 解(与 PC/浏览器容错一致)。
//   仅在 JPEG 分支的 open→close 窗口内非零, 且解码是单渲染任务同步串行, 无并发问题。
static int64_t g_jpegStreamBase = 0;

// [2026-09-27] 扫描文件找到应被解码的"真实"起点偏移。
//   正常文件: 仅一个 SOI(FFD8, 在 0) 且其后有 EOI(FFD9) -> 返回 0(从头解码)。
//   损坏文件(前段被截断/拼接了第二段, 如下载-追加 bug 产物): 第一个 SOI 之后、第一个 EOI 之前
//   又出现第二个 SOI -> 说明第一段是残片, 真正的图从第二个 SOI 开始 -> 返回该偏移。
//   与 PC/浏览器容错行为一致: 跳过坏前缀, 解码内嵌的完整 JPEG, 而不是直接崩。
// 入参: path - SD 卡上的 JPEG 路径。
// 返回值: 应作为解码起点的文件偏移(>=0); 0 = 原文件本就正常, 无需偏移。
static int64_t findEmbeddedJpegStart(const std::string& path) {
  HalFile f;
  if (!Storage.openFileForRead("Cover", path.c_str(), f) || !f.isOpen()) return 0;
  const int64_t total = static_cast<int64_t>(f.fileSize64());
  if (total < 4) { f.close(); return 0; }

  // 逐块字节扫描定位 SOI/EOI。JPEG 熵编码数据里 FF 必以 FF00 填充, 故裸 FFD8/FFD9 不会误现于
  // 正常 JPEG 内部, 可直接用 2 字节序列定位。跨块保留上一字节以匹配跨边界的 2 字节标记。
  // 优化: 一旦确认"第一张完整(已有 SOI+EOI)"即可停(正常文件不必扫全程); 找到第二枚 SOI 也可提前停。
  constexpr size_t kBuf = 4096;
  std::vector<uint8_t> buf(kBuf);
  int64_t firstSoi = -1, firstEoi = -1, secondSoi = -1;
  int64_t pos = 0;
  int prev = -1;  // 跨块保留的上一字节(-1 = 块首之前无字节)
  while (pos < total && secondSoi < 0 && !(firstSoi >= 0 && firstEoi >= 0)) {
    const size_t toRead = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(kBuf), total - pos));
    const int n = static_cast<int>(f.read(buf.data(), toRead));
    if (n <= 0) break;
    for (int i = 0; i < n; ++i) {
      const int cur = buf[i];
      if (prev == 0xFF) {
        if (cur == 0xD8) {  // SOI
          const int64_t off = pos + i - 1;  // FFD8 的 FF 落在 buf[i-1]
          if (firstSoi < 0) firstSoi = off;
          else if (secondSoi < 0) secondSoi = off;
        } else if (cur == 0xD9) {  // EOI
          if (firstSoi >= 0 && firstEoi < 0) firstEoi = pos + i - 1;
        }
      }
      prev = cur;
    }
    pos += n;
  }
  f.close();

  // 损坏判定: 存在第二枚 SOI, 且它出现在第一枚 EOI 之前 -> 第一段是残片, 真图在第二枚 SOI。
  if (secondSoi >= 0 && (firstEoi < 0 || secondSoi < firstEoi)) return secondSoi;
  return 0;  // 正常单张 JPEG(或两段都完整), 从头解码
}

static void* coverSdOpen(const char* szFilename, int32_t* pFileSize) {
  auto* f = new (std::nothrow) HalFile();
  if (!f) return nullptr;
  if (!Storage.openFileForRead("Cover", szFilename, *f) || !f->isOpen()) {
    delete f;
    return nullptr;
  }
  const int64_t sz = static_cast<int64_t>(f->fileSize64());
  // [2026-09-27] 损坏 JPEG 容错: 若调用方已通过 findEmbeddedJpegStart 算出真实起点 g_jpegStreamBase,
  // 则把"逻辑流"起点偏移到该处——库仍以为从 0 开始, 物理读/seek 都加上 base, 从而跳过坏前缀。
  //   逻辑流长度同步缩短为 (sz - base), 避免库把偏移后的位置误判为越界 EOF。
  const int64_t base = g_jpegStreamBase;
  if (base > 0 && base < sz) {
    const int64_t remain = sz - base;
    *pFileSize = static_cast<int32_t>(remain > 0x7FFFFFFFLL ? 0x7FFFFFFF : remain);
    f->seekSet(static_cast<size_t>(base));  // 物理定位到内嵌 JPEG 起点
  } else {
    *pFileSize = (sz > 0x7FFFFFFFLL) ? 0x7FFFFFFF : static_cast<int32_t>(sz);
  }
  return f;
}
static void coverSdClose(void* fHandle) {
  auto* f = static_cast<HalFile*>(fHandle);
  if (f) { f->close(); delete f; }
}
static int32_t coverSdReadPng(PNGFILE* pFile, uint8_t* pBuf, int32_t iLen) {
  auto* f = static_cast<HalFile*>(pFile->fHandle);
  if (!f || !f->isOpen()) return -1;
  const int n = static_cast<int>(f->read(pBuf, static_cast<size_t>(iLen)));
  if (n > 0) pFile->iPos += n;  // 维护库约定的文件位置
  return (n > 0) ? static_cast<int32_t>(n) : 0;
}
static int32_t coverSdSeekPng(PNGFILE* pFile, int32_t iPosition) {
  auto* f = static_cast<HalFile*>(pFile->fHandle);
  if (!f) return -1;
  pFile->iPos = iPosition;  // 维护库约定的文件位置(绝对定位)
  return f->seekSet(static_cast<size_t>(iPosition)) ? 0 : -1;
}
static int32_t coverSdReadJpg(JPEGFILE* pFile, uint8_t* pBuf, int32_t iLen) {
  auto* f = static_cast<HalFile*>(pFile->fHandle);
  if (!f || !f->isOpen()) return -1;
  const int n = static_cast<int>(f->read(pBuf, static_cast<size_t>(iLen)));
  if (n > 0) pFile->iPos += n;  // 维护库约定的文件位置(JPEGGetMoreData 据此判断是否需要继续读)
  return (n > 0) ? static_cast<int32_t>(n) : 0;
}
static int32_t coverSdSeekJpg(JPEGFILE* pFile, int32_t iPosition) {
  auto* f = static_cast<HalFile*>(pFile->fHandle);
  if (!f) return -1;
  // [2026-09-27] 损坏 JPEG 容错: 库传入的 iPosition 是相对"内嵌 JPEG"的逻辑(0 基)位置,
  //   物理需加 g_jpegStreamBase 偏移到真实文件位置; pFile->iPos 仍记逻辑位置供库自身判断进度。
  const int64_t phys = static_cast<int64_t>(iPosition) + g_jpegStreamBase;
  pFile->iPos = iPosition;
  return f->seekSet(static_cast<size_t>(phys > 0 ? phys : 0)) ? 0 : -1;
}

// 作用: 复用 decodeTo1bpp 的 fit/letterbox/1bpp 逻辑, 但从 SD 文件【流式】解码(不读整文件入 RAM)。
//       关键: 避免 Storage.readFile 把 ~5.6KB 整文件读进堆, 使 PNG 解码器对象(~47KB)在
//       下载线程退出、16KB 栈释放后的空闲堆(~57KB)下可实例化, 解出缩略图(详见 main.cpp 调用处)。
//       解码器对象用 nothrow new, 失败直接返回 false(绝不 abort/reboot); 用完显式 dec->close() 释放 HalFile*。
// 入参/返回值: 同 decodeTo1bpp(path 版)。directPlot 见 decodeTo1bpp 说明(Route A 直写帧缓冲)。
bool decodeTo1bppFromFile(const std::string& path, int outW, int outH, bool rotate90CCW,
                          bool invert, std::vector<uint8_t>& outBmp, int& outWout, int& outHout,
                          std::function<void(int, int, bool)> directPlot, const uint8_t* gammaLut,
                          bool halftoneDither, bool coverFit) {
  outWout = 0; outHout = 0;
  if (outW <= 0 || outH <= 0) return false;
  if (!Storage.exists(path.c_str())) return false;
  const bool direct = !!directPlot;  // Route A 直写模式

  // 嗅探格式: 仅读前 8 字节, 不全量读入 RAM。
  bool isPng = false, isJpeg = false;
  {
    HalFile f;
    if (!Storage.openFileForRead("Cover", path.c_str(), f) || !f.isOpen()) return false;
    uint8_t hdr[8] = {0};
    const int n = static_cast<int>(f.read(hdr, sizeof(hdr)));
    if (n >= 8) {
      isPng  = (hdr[0] == 0x89 && hdr[1] == 'P' && hdr[2] == 'N' && hdr[3] == 'G');
      isJpeg = (hdr[0] == 0xFF && hdr[1] == 0xD8 && hdr[2] == 0xFF);
    }
  }
  if (!isPng && !isJpeg) return false;

  // [全屏解码探针] 已观察完成(52992B=52KB>largest 31KB, 全屏无解), 关回 false 恢复自适应收缩。
  constexpr bool kFullscreenDecodeProbe = false;
  if (kFullscreenDecodeProbe) {
    const size_t decFixed = isPng ? (47 * 1024) : (18 * 1024);  // 解码器对象硬下限
    const size_t tmpRow = (static_cast<size_t>(outW) + 7) / 8;
    const size_t tmpNeed = tmpRow * static_cast<size_t>(outH);  // 1bpp 临时位图
    const size_t freeB = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    const size_t largestB = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    LOG_INF("Cover", "FULLSCREEN PROBE req %dx%d: decoder~%u tmp=%u outBmp~%u peak~%u | free=%u largest=%u",
            outW, outH, (unsigned)decFixed, (unsigned)tmpNeed, (unsigned)tmpNeed,
            (unsigned)(decFixed + tmpNeed + tmpNeed), (unsigned)freeB, (unsigned)largestB);
    // 不收缩: 保持 outW/outH 为请求的全屏尺寸, 让后续 new tmp 自然失败(nothrow, 不崩)以暴露缺口
  } else {
    shrinkFitToHeap(isPng, outW, outH, direct);
    if (outW <= 0 || outH <= 0) {
      // [2026-09-07] 这是无 PSRAM 板解 PNG【最常见】的失败点: 堆水位检查判定"连解码器都放不下"
      //   而直接放弃(见 shrinkFitToHeap 内的 "skip decode (heap too low)"), 此时压根没走到
      //   new PNG(), 库内部 iError 没有值。必须显式置 PNG_MEM_ERROR, 否则上层会读到旧值 0,
      //   把"堆不足"误显示成 "decode failed (SUCCESS)"。
      if (isPng) g_lastPngErr = PNG_MEM_ERROR;
      return false;
    }
  }

  // 未旋转贴合盒子：旋转时先按 (outH,outW) 解码，旋转后恰好等于 (outW,outH)。
  Job job;
  job.fitW = rotate90CCW ? outH : outW;
  job.fitH = rotate90CCW ? outW : outH;
  job.tmpRowBytes = (job.fitW + 7) / 8;
  const size_t tmpSize = static_cast<size_t>(job.tmpRowBytes) * job.fitH;
  job.tmp = nullptr;  // 延迟到解码器分配之后再分配(见下方分支)
  job.rotate90CCW = rotate90CCW;
  job.invert = invert;
  job.direct = direct;
  job.plot = std::move(directPlot);  // 直写回调(空则旧路径)
  job.gammaLut = gammaLut;           // [2026-09-16] 照片 gamma 加深 LUT(nullptr=恒等)
  job.halftone = halftoneDither;     // [2026-09-16] 照片聚集网点抖动(false=FS/Bayer 原路径)
  job.coverFit = coverFit;           // [2026-09-20] 满屏裁剪(false=contain 留白, 封面/壁纸默认不变)
  // 直写模式: 输出尺寸(旋转后)提前设定, 供回调在绘制前据此做居中偏移。
  if (direct) {
    outWout = rotate90CCW ? job.fitH : job.fitW;
    outHout = rotate90CCW ? job.fitW : job.fitH;
  }

  // FS 抖动器: 栈上只放 ~40B 的字段结构体, 真正的行缓冲在堆(见 fsInit);
  //   在【解码器对象 new 之后】才装配(fsArm), 避免抢占解码器需要的最大连续块。
  FsDither dither;
  bool ok = false;
  if (isJpeg) {
    // 作用: JPEGDEC::open(文件名, 回调组, jpegDraw) -> 逐 MCU 块回调 jpegDraw。
    // 关键分配顺序: 解码器对象(~17.5KB)是【最大单块】分配, 必须先于 job.tmp 分配,
    //   否则 ~32KB 最大连续块会被 tmp 占掉, 之后 17.5KB 解码器无足够连续空间 -> new 返回 nullptr。
    //   故先 new JPEGDEC(), 再 new job.tmp, 让解码器抢到最大连续块, tmp 填入剩余碎片。
    //   直写模式(Route A)跳过 tmp: 像素经 plot 直写帧缓冲, 不再需贴合盒 1bpp 缓冲。
    auto dec = std::unique_ptr<JPEGDEC>(new (std::nothrow) JPEGDEC());
    if (!dec) {
      LOG_ERR("Cover", "decode JPEG alloc failed (need=%u free=%u largest=%u)", (unsigned)sizeof(JPEGDEC),
              (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
      return false;  // 此刻 job.tmp 尚未分配, 无需释放
    }
    if (!job.direct) {
      job.tmp = new (std::nothrow) uint8_t[tmpSize];  // nothrow: 失败返回 nullptr 而非 std::terminate
      if (!job.tmp) {
        LOG_ERR("Cover", "decode(tmp) alloc failed (%u bytes)", (unsigned)tmpSize);
        dec->close();
        return false;
      }
      memset(job.tmp, 0xFF, tmpSize);  // 初始化全白（bit1）
    }
    if (!job.halftone) fsArm(job, dither, "jpg-sd");  // 解码器已就位, 此时申请 FS 行缓冲最安全; halftone 不装配(走聚集网点)
    // 注意: JPEGDEC 的 open()/decode() 约定为【1=成功, 0=失败】(与 PNGdec 的 0=成功相反!)。
    //   原代码写成 == 0, 把"成功"误判为"失败"分支, 导致 open 实际成功时也打印 "JPEG open failed" 且根本不解码。
    s_dbgDrawCalls = 0;  // [DIAG 2026-09-07] 进入解码前清零, 统计本次解码触发了多少次像素回调
    // [2026-09-27] 损坏 JPEG 容错: 解码前先嗅探"前段被截断、内嵌完整 JPEG"的损坏签名, 把解码起点偏移到
    //   第二枚 SOI, 与 PC/浏览器容错一致; 正常文件返回 0, 行为完全不变。窗口内非零, dec->close 后复位。
    g_jpegStreamBase = findEmbeddedJpegStart(path);
    if (g_jpegStreamBase > 0) {
      LOG_INF("Cover", "[COMPAT] broken JPEG detected, decoding from embedded SOI offset=%lld: %s",
              (long long)g_jpegStreamBase, path.c_str());
    }
    if (dec->open(path.c_str(), coverSdOpen, coverSdClose, coverSdReadJpg, coverSdSeekJpg, jpegDraw) == 1) {
      // [2026-09-21 关键修复二] setPixelType 必须【open 之后】调: JPEGDEC 所有 open*() 第一行
      //   memset(&_jpeg,0,...) 会把 ucPixelType 抹回默认 RGB565 —— 此前在 open 前设置, 实机
      //   照片一直按 RGB565(iBpp=16) 解码, [2026-09-03] 切 EIGHT_BIT_GRAYSCALE 的改动从未生效。
      //   灰度直出: e-ink 是 B/W, 亮度直出比 RGB565->lum 更省(一半像素流量)且是 jpeg.inl 渐进式
      //   补丁的官方验证路径。回调在 iBpp==8 时按 uint8_t 亮度解读(见 jpegDraw)。
      dec->setPixelType(EIGHT_BIT_GRAYSCALE);
      job.srcW = dec->getWidth();
      job.srcH = dec->getHeight();
      // [2026-10-19 大图降采样解码] 超大 JPEG(如 3681x5118=18.8MP)此前按原始尺寸全量解码:
      //   1884 万次像素回调 -> ImageViewer 实测 67s"假死", 期间按键/壁纸等并发操作在低堆窗口
      //   里竞态(实测 _prevFb ensure 失败 / baseless 全刷 / 极端时序闪退)。
      //   修复: 用 JPEGDEC 原生缩放(JPEG_SCALE_HALF/QUARTER/EIGHTH, 库内 MCU 级降采样,
      //   回调坐标即缩后坐标, 见 jpeg.inl:5058 mcuCX>>=iScaleShift / :5315 iCurW>>=iScaleShift),
      //   把解码像素数压到预算内。缩后尺寸直接作为 job.srcW/srcH 参与 sw/sh -> fw/fh 映射,
      //   回调坐标与映射同处缩放空间, 几何完全自洽; 输出目标 fw/fh 不变, 观感一致。
      //   档位选择: 像素预算 kMaxDecodePx(~1.5MP ≈ 5s @ ~3.6us/px)内取【最小】缩放档(画质优先),
      //   且缩后两边都 >= fit 盒一半(避免缩过头再放大发糊); 渐进式 JPEG 不干预(库内已强制
      //   JPEG_SCALE_EIGHTH, 见 jpeg.inl:4975, 再叠加我们的档位会两档位冲突)。
      int scaleOpt = 0;  // 传给 dec->decode 的 iOptions(0=原尺寸)
      {
        const long long srcPx = static_cast<long long>(job.srcW) * job.srcH;
        constexpr long long kMaxDecodePx = 1500LL * 1000;
        const bool progressive = (dec->getJPEGType() == 1);  // 作用: getJPEGType() -> 0=baseline 1=progressive
        if (!progressive && srcPx > kMaxDecodePx) {
          const int halfFitW = job.fitW / 2;
          const int halfFitH = job.fitH / 2;
          static const struct { int div; int opt; } kScales[] = {
              {2, JPEG_SCALE_HALF}, {4, JPEG_SCALE_QUARTER}, {8, JPEG_SCALE_EIGHTH},
          };
          for (const auto& sc : kScales) {
            const long long sw2 = static_cast<long long>(job.srcW) / sc.div;
            const long long sh2 = static_cast<long long>(job.srcH) / sc.div;
            if (sw2 * sh2 <= kMaxDecodePx && sw2 >= halfFitW && sh2 >= halfFitH) {
              scaleOpt = sc.opt;
              job.srcW = static_cast<int>(sw2);
              job.srcH = static_cast<int>(sh2);
              break;
            }
          }
        }
      }
      const long long sw = static_cast<long long>(job.fitW) * 1000 / (job.srcW ? job.srcW : 1);
      const long long sh = static_cast<long long>(job.fitH) * 1000 / (job.srcH ? job.srcH : 1);
      // [2026-09-20] contain 取 min 缩放比(留白); coverFit 取 max(铺满, offX/offY 变负=居中裁剪,
      //   超界像素由 emitShaded 入口的边界检查丢弃)。不拉伸变形, 只裁剪。
      const long long s = job.coverFit ? ((sw > sh) ? sw : sh) : ((sw < sh) ? sw : sh);
      job.fw = static_cast<int>(static_cast<long long>(job.srcW) * s / 1000);
      job.fh = static_cast<int>(static_cast<long long>(job.srcH) * s / 1000);
      if (job.fw < 1) job.fw = 1;
      if (job.fh < 1) job.fh = 1;
      job.offX = (job.fitW - job.fw) / 2;
      job.offY = (job.fitH - job.fh) / 2;
      LOG_INF("Cover", "[DIAG] JPEG open ok: src=%dx%d fit=%dx%d fw/fh=%d/%d off=%d/%d direct=%d scaleOpt=%d",
              dec->getWidth(), dec->getHeight(), job.fitW, job.fitH, job.fw, job.fh, job.offX, job.offY,
              (int)direct, scaleOpt);
      s_job = &job;
      const int dr = dec->decode(0, 0, scaleOpt);  // 1=成功, 0=失败; scaleOpt=原生缩放档(0=原尺寸)
      s_job = nullptr;
      if (dr != 1) {
        g_lastJpegErr = dec->getLastError();  // 透传根因(见 SleepActivity 失败日志)
        LOG_ERR("Cover", "JPEG decode failed (err=%d): %s", g_lastJpegErr, path.c_str());
      } else {
        LOG_INF("Cover", "[DIAG] JPEG decode ok: dr=%d drawCalls=%d src=%dx%d", dr, s_dbgDrawCalls, job.srcW, job.srcH);
      }
      ok = (dr == 1);
    } else {
      g_lastJpegErr = dec->getLastError();  // 透传根因(见 SleepActivity 失败日志)
      LOG_ERR("Cover", "JPEG open failed (err=%d): %s", g_lastJpegErr, path.c_str());
    }
    dec->close();  // 释放 HalFile* (库内部 decode 不会自动 close)
    g_jpegStreamBase = 0;  // [2026-09-27] 复位偏移, 避免泄漏到 PNG 分支或下次解码
  } else {
    // 作用: PNG::open(文件名, 回调组, pngDraw) -> 逐行回调 pngDraw。
    // 同 JPEG: PNGIMAGE 对象(~47KB)更是最大单块, 必须先于 job.tmp 分配。直写模式跳过 tmp。
    auto dec = std::unique_ptr<PNG>(new (std::nothrow) PNG());
    if (!dec) {
      // 打印堆实况: 有了 sizeof(PNG) 的真实需求与当时的 free/largest, 一眼可判断是
      //   "总内存不够" 还是 "碎片化导致连续块不够"(后者需靠 releasePrevFrameBuffer 之类的手段)。
      // [2026-09-07] 解码器对象都没 new 出来, 库内部 iError 根本没有机会被赋值, 故这里显式置
      //   PNG_MEM_ERROR(3) 供上层透传 —— 这是无 PSRAM 板解 PNG 最常见的失败根因。
      g_lastPngErr = PNG_MEM_ERROR;
      LOG_ERR("Cover", "decode PNG alloc failed (need=%u free=%u largest=%u)", (unsigned)sizeof(PNG),
              (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
      return false;
    }
    if (!job.direct) {
      job.tmp = new (std::nothrow) uint8_t[tmpSize];
      if (!job.tmp) {
        g_lastPngErr = PNG_MEM_ERROR;
        LOG_ERR("Cover", "decode(tmp) alloc failed (%u bytes)", (unsigned)tmpSize);
        dec->close();
        return false;
      }
      memset(job.tmp, 0xFF, tmpSize);
    }
    if (!job.halftone) fsArm(job, dither, "png-sd");  // 解码器已就位, 此时申请 FS 行缓冲最安全; halftone 不装配(走聚集网点)
    job.png = dec.get();
    if (dec->open(path.c_str(), coverSdOpen, coverSdClose, coverSdReadPng, coverSdSeekPng, pngDraw) == 0) {
      job.srcW = dec->getWidth();
      job.srcH = dec->getHeight();
      const long long sw = static_cast<long long>(job.fitW) * 1000 / (job.srcW ? job.srcW : 1);
      const long long sh = static_cast<long long>(job.fitH) * 1000 / (job.srcH ? job.srcH : 1);
      // [2026-09-20] contain 取 min 缩放比(留白); coverFit 取 max(铺满, offX/offY 变负=居中裁剪,
      //   超界像素由 emitShaded 入口的边界检查丢弃)。不拉伸变形, 只裁剪。
      const long long s = job.coverFit ? ((sw > sh) ? sw : sh) : ((sw < sh) ? sw : sh);
      job.fw = static_cast<int>(static_cast<long long>(job.srcW) * s / 1000);
      job.fh = static_cast<int>(static_cast<long long>(job.srcH) * s / 1000);
      if (job.fw < 1) job.fw = 1;
      if (job.fh < 1) job.fh = 1;
      job.offX = (job.fitW - job.fw) / 2;
      job.offY = (job.fitH - job.fh) / 2;
      s_job = &job;
      // 作用: PNG::decode(pUser, iOptions) -> int, 逐行回调 pngDraw; 0=成功。
      //       非 0 时取 getLastError() 透传根因(QUIT_EARLY=上层回调中止 / DECODE_ERROR=数据损坏
      //       / MEM_ERROR 等), 否则上层只能看到笼统的 "Unsupported or corrupt image"。
      const int dr = dec->decode(nullptr, 0);
      s_job = nullptr;
      ok = (dr == 0);
      if (!ok) {
        g_lastPngErr = dec->getLastError();
        LOG_ERR("Cover", "PNG decode failed (err=%d %s): %s", g_lastPngErr, pngErrorString(g_lastPngErr),
                path.c_str());
      }
    } else {
      // 作用: PNG::getLastError() -> int, 取库内部错误码(INVALID_FILE=非PNG/IHDR错/截断,
      //       UNSUPPORTED_FEATURE=隔行或位深>8, TOO_BIG=单行超限)。
      g_lastPngErr = dec->getLastError();
      LOG_ERR("Cover", "PNG open failed (err=%d %s): %s", g_lastPngErr, pngErrorString(g_lastPngErr),
              path.c_str());
    }
    job.png = nullptr;
    dec->close();  // 释放 HalFile* (库内部 decode 不会自动 close)
  }

  if (ok) {
    // [2026-09-21] 行组收尾: 补喂因解码提前结束而未到右缘的最后一组(正常路径此处为空操作)。
    //   必须早于 fsFinish —— grpFlush 喂出的像素仍要进 FS 行累积。
    if (job.grp) grpFlush(job);
    // FS 收尾: 输出最后一条仍在累积的目标行(必须早于 produceOutput —— 它读 tmp 做旋转/反转)。
    //   未被命中的尾部行是 letterbox 留白: 非直写 tmp 已 memset 全白, 直写调用方已清屏, 无需补画。
    if (job.fs) fsFinish(job);
    // 直写模式: 像素已通过 plot 直接交给调用方(写帧缓冲), 无需再产出 outBmp; outWout/outHout 已提前设定。
    if (!job.direct) {
      ok = produceOutput(job, rotate90CCW, invert, outBmp, outWout, outHout);
    }
  }
  // FS 行缓冲必须在 produceOutput 之后、函数返回之前释放: 它只在解码/落点期间有用。
  if (job.fs) {
    fsFree(dither);
    job.fs = nullptr;
  }
  // [2026-09-21] 行组重组缓冲同窗口释放(只在 JPEG 解码期间存在, 无论成败都要归还堆)。
  if (job.grp) {
    delete[] job.grp;
    job.grp = nullptr;
  }
  if (job.tmp) delete[] job.tmp;
  return ok;
}

bool decodeTo1bpp(const uint8_t* data, size_t len, int outW, int outH, bool rotate90CCW, bool invert,
                  std::vector<uint8_t>& outBmp, int& outWout, int& outHout,
                  std::function<void(int, int, bool)> directPlot, const uint8_t* gammaLut,
                  bool halftoneDither, bool coverFit) {
  outWout = 0;
  outHout = 0;
  if (!data || len < 8 || outW <= 0 || outH <= 0) return false;
  const bool direct = !!directPlot;  // Route A 直写模式

  // 作用: 按 magic bytes 嗅探真实格式，兼容扩展名与内容不符的情况。
  const bool isJpeg = (data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF);
  const bool isPng = (len >= 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G');
  if (!isJpeg && !isPng) return false;

  // 堆水位前置判断 + 自适应收缩(详见 shrinkFitToHeap): 解码器对象本身(PNG ~47KB / JPEG ~17.5KB)是硬性下限,
  // 无法靠缩小输出规避; 故按当前剩余 DRAM 动态收缩 fit 尺寸(保持宽高比), 让解码"能成功且绝不 OOM/重启";
  // 连最小尺寸(64x80)都放不下解码器才放弃。直写模式下仅解码器需分配, 不收缩(允许解全屏)。
  shrinkFitToHeap(isPng, outW, outH, direct);
  if (outW <= 0 || outH <= 0) {
    // [2026-09-07] 同 decodeTo1bppFromFile: 堆水位检查放弃时显式置 PNG_MEM_ERROR。
    if (isPng) g_lastPngErr = PNG_MEM_ERROR;
    return false;
  }

  // 未旋转贴合盒子：旋转时先按 (outH,outW) 解码，旋转后恰好等于 (outW,outH)。
  Job job;
  job.fitW = rotate90CCW ? outH : outW;
  job.fitH = rotate90CCW ? outW : outH;
  job.tmpRowBytes = (job.fitW + 7) / 8;
  const size_t tmpSize = static_cast<size_t>(job.tmpRowBytes) * job.fitH;
  job.tmp = nullptr;  // 延迟到解码器分配之后再分配(见下方分支)
  job.rotate90CCW = rotate90CCW;
  job.invert = invert;
  job.direct = direct;
  job.plot = std::move(directPlot);  // 直写回调(空则旧路径)
  job.gammaLut = gammaLut;           // [2026-09-16] 照片 gamma 加深 LUT(nullptr=恒等)
  job.halftone = halftoneDither;     // [2026-09-16] 照片聚集网点抖动(false=FS/Bayer 原路径)
  job.coverFit = coverFit;           // [2026-09-20] 满屏裁剪(false=contain 留白, 封面/壁纸默认不变)
  // 直写模式: 输出尺寸(旋转后)提前设定, 供回调在绘制前据此做居中偏移。
  if (direct) {
    outWout = rotate90CCW ? job.fitH : job.fitW;
    outHout = rotate90CCW ? job.fitW : job.fitH;
  }

  // FS 抖动器: 栈上只放 ~40B 的字段结构体, 真正的行缓冲在堆(见 fsInit);
  //   在【解码器对象 new 之后】才装配(fsArm), 避免抢占解码器需要的最大连续块。
  FsDither dither;
  bool ok = false;
  if (isJpeg) {
    // 作用: JPEGDEC::openRAM(pData, iDataSize, pfnDraw) -> 解析完头部后 getWidth/getHeight 可用。
    // 注意: 本工程 -fno-exceptions, make_unique 底层 new 失败会 std::terminate -> reboot;
    //       故改用 nothrow new, 失败直接 clean 释放并返回 false(绝不 abort)。
    // 关键分配顺序: 解码器对象(~17.5KB)是【最大单块】分配, 必须先于 job.tmp 分配,
    //   否则 ~32KB 最大连续块被 tmp 占掉, 之后 17.5KB 解码器无足够连续空间 -> new 返回 nullptr。
    //   直写模式(Route A)跳过 tmp: 像素经 plot 直写帧缓冲, 不再需贴合盒 1bpp 缓冲。
    auto dec = std::unique_ptr<JPEGDEC>(new (std::nothrow) JPEGDEC());
    if (!dec) {
      LOG_ERR("Cover", "decode JPEG alloc failed (need=%u free=%u largest=%u)", (unsigned)sizeof(JPEGDEC),
              (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
      return false;  // 此刻 job.tmp 尚未分配, 无需释放
    }
    if (!job.direct) {
      job.tmp = new (std::nothrow) uint8_t[tmpSize];  // nothrow: 失败返回 nullptr 而非 std::terminate
      if (!job.tmp) {
        LOG_ERR("Cover", "decode tmp alloc failed (%u bytes)", (unsigned)tmpSize);
        return false;
      }
      memset(job.tmp, 0xFF, tmpSize);  // 初始化全白（bit1）
    }
    if (!job.halftone) fsArm(job, dither, "jpg-ram");  // 解码器已就位, 此时申请 FS 行缓冲最安全; halftone 不装配(走聚集网点)
    // 注意: JPEGDEC 约定 open()/decode() 返回【1=成功, 0=失败】; 原代码写成 == 0 把成功判成失败分支。
    if (dec->openRAM(const_cast<uint8_t*>(data), static_cast<int>(len), jpegDraw) == 1) {
      // [2026-09-21 关键修复二] setPixelType 必须【openRAM 之后】调: openRAM 第一行
      //   memset(&_jpeg,0,...) 会把 ucPixelType 抹回默认 RGB565(同 decodeTo1bppFromFile 处注释)。
      dec->setPixelType(EIGHT_BIT_GRAYSCALE);
      job.srcW = dec->getWidth();
      job.srcH = dec->getHeight();
      // 计算缩放比（min(fit/src)）与留白偏移，避免拉伸变形。
      const long long sw = static_cast<long long>(job.fitW) * 1000 / (job.srcW ? job.srcW : 1);
      const long long sh = static_cast<long long>(job.fitH) * 1000 / (job.srcH ? job.srcH : 1);
      // [2026-09-20] contain 取 min 缩放比(留白); coverFit 取 max(铺满, offX/offY 变负=居中裁剪,
      //   超界像素由 emitShaded 入口的边界检查丢弃)。不拉伸变形, 只裁剪。
      const long long s = job.coverFit ? ((sw > sh) ? sw : sh) : ((sw < sh) ? sw : sh);
      job.fw = static_cast<int>(static_cast<long long>(job.srcW) * s / 1000);
      job.fh = static_cast<int>(static_cast<long long>(job.srcH) * s / 1000);
      if (job.fw < 1) job.fw = 1;
      if (job.fh < 1) job.fh = 1;
      job.offX = (job.fitW - job.fw) / 2;
      job.offY = (job.fitH - job.fh) / 2;
      s_job = &job;
      // 作用: JPEGDEC::decode(x, y, iOptions) -> 逐 MCU 块回调 jpegDraw，把像素写入 tmp。1=成功。
      const int dr = dec->decode(0, 0, 0);
      s_job = nullptr;
      if (dr != 1) {
        g_lastJpegErr = dec->getLastError();  // 透传根因
        LOG_ERR("Cover", "JPEG decode failed (err=%d)", g_lastJpegErr);
      }
      ok = (dr == 1);
    } else {
      g_lastJpegErr = dec->getLastError();  // 透传根因(openRAM 失败)
      LOG_ERR("Cover", "JPEG open failed (err=%d)", g_lastJpegErr);
    }
  } else {
    // 作用: PNG::openRAM(pData, iDataSize, pfnDraw) -> 逐行回调 pngDraw。
    // 同 JPEG: PNGIMAGE 对象(~47KB)更是最大单块, 必须先于 job.tmp 分配。直写模式跳过 tmp。
    auto dec = std::unique_ptr<PNG>(new (std::nothrow) PNG());
    if (!dec) {
      // 打印堆实况: 有了 sizeof(PNG) 的真实需求与当时的 free/largest, 一眼可判断是
      //   "总内存不够" 还是 "碎片化导致连续块不够"(后者需靠 releasePrevFrameBuffer 之类的手段)。
      // [2026-09-07] 同 SD 版: 解码器对象 new 失败时库内部 iError 未被赋值, 显式置 PNG_MEM_ERROR。
      g_lastPngErr = PNG_MEM_ERROR;
      LOG_ERR("Cover", "decode PNG alloc failed (need=%u free=%u largest=%u)", (unsigned)sizeof(PNG),
              (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
      return false;
    }
    if (!job.direct) {
      job.tmp = new (std::nothrow) uint8_t[tmpSize];
      if (!job.tmp) {
        g_lastPngErr = PNG_MEM_ERROR;
        LOG_ERR("Cover", "decode tmp alloc failed (%u bytes)", (unsigned)tmpSize);
        return false;
      }
      memset(job.tmp, 0xFF, tmpSize);
    }
    if (!job.halftone) fsArm(job, dither, "png-ram");  // 解码器已就位, 此时申请 FS 行缓冲最安全; halftone 不装配(走聚集网点)
    job.png = dec.get();
    if (dec->openRAM(const_cast<uint8_t*>(data), static_cast<int>(len), pngDraw) == 0) {
      job.srcW = dec->getWidth();
      job.srcH = dec->getHeight();
      const long long sw = static_cast<long long>(job.fitW) * 1000 / (job.srcW ? job.srcW : 1);
      const long long sh = static_cast<long long>(job.fitH) * 1000 / (job.srcH ? job.srcH : 1);
      // [2026-09-20] contain 取 min 缩放比(留白); coverFit 取 max(铺满, offX/offY 变负=居中裁剪,
      //   超界像素由 emitShaded 入口的边界检查丢弃)。不拉伸变形, 只裁剪。
      const long long s = job.coverFit ? ((sw > sh) ? sw : sh) : ((sw < sh) ? sw : sh);
      job.fw = static_cast<int>(static_cast<long long>(job.srcW) * s / 1000);
      job.fh = static_cast<int>(static_cast<long long>(job.srcH) * s / 1000);
      if (job.fw < 1) job.fw = 1;
      if (job.fh < 1) job.fh = 1;
      job.offX = (job.fitW - job.fw) / 2;
      job.offY = (job.fitH - job.fh) / 2;
      s_job = &job;
      // 作用: PNG::decode(pUser, iOptions) -> 逐行回调 pngDraw; 0=成功。
      const int dr = dec->decode(nullptr, 0);
      s_job = nullptr;
      ok = (dr == 0);
      if (!ok) {
        g_lastPngErr = dec->getLastError();
        LOG_ERR("Cover", "PNG decode failed (err=%d %s)", g_lastPngErr, pngErrorString(g_lastPngErr));
      }
    } else {
      // 作用: PNG::getLastError() -> int, 取库内部错误码透传根因(openRAM 已判定失败)。
      g_lastPngErr = dec->getLastError();
      LOG_ERR("Cover", "PNG openRAM failed (err=%d %s)", g_lastPngErr, pngErrorString(g_lastPngErr));
    }
    job.png = nullptr;
  }

  if (ok) {
    // [2026-09-21] 行组收尾: 补喂因解码提前结束而未到右缘的最后一组(正常路径此处为空操作)。
    //   必须早于 fsFinish —— grpFlush 喂出的像素仍要进 FS 行累积。
    if (job.grp) grpFlush(job);
    // FS 收尾: 输出最后一条仍在累积的目标行(必须早于 produceOutput —— 它读 tmp 做旋转/反转)。
    //   未被命中的尾部行是 letterbox 留白: 非直写 tmp 已 memset 全白, 直写调用方已清屏, 无需补画。
    if (job.fs) fsFinish(job);
    // 直写模式: 像素已通过 plot 直接交给调用方(写帧缓冲), 无需再产出 outBmp; outWout/outHout 已提前设定。
    if (!job.direct) {
      ok = produceOutput(job, rotate90CCW, invert, outBmp, outWout, outHout);
    }
  }
  // FS 行缓冲必须在 produceOutput 之后、函数返回之前释放: 它只在解码/落点期间有用。
  if (job.fs) {
    fsFree(dither);
    job.fs = nullptr;
  }
  // [2026-09-21] 行组重组缓冲同窗口释放(只在 JPEG 解码期间存在, 无论成败都要归还堆)。
  if (job.grp) {
    delete[] job.grp;
    job.grp = nullptr;
  }
  if (job.tmp) delete[] job.tmp;
  return ok;
}

bool loadFromSd(const std::string& bookDir, int outW, int outH, bool rotate90CCW, bool invert,
                std::vector<uint8_t>& outBmp, int& outWout, int& outHout) {
  const std::string path = bookDir + "/cover.png";
  if (!Storage.exists(path.c_str())) return false;
  // 堆水位前置判断：剩余内部 DRAM 不足以容纳"文件缓冲 + 解码器"时，直接放弃解码，
  // 避免 new 失败触发 std::terminate → abort() → reboot（见 issue #5 / 本轮崩溃日志）。
  if (!heapHasRoom(kMinFreeForLoad)) {
    LOG_INF("Cover", "skip decode (low heap): %s", path.c_str());
    return false;
  }
  // 作用: HalStorage::readFile(path) -> String（二进制安全，length() 为字节数）。
  const String buf = Storage.readFile(path.c_str());
  if (buf.length() == 0) return false;
  return decodeTo1bpp(reinterpret_cast<const uint8_t*>(buf.c_str()), buf.length(), outW, outH, rotate90CCW,
                      invert, outBmp, outWout, outHout);
}

}  // namespace CoverImage
