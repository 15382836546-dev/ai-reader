// Pdf.cpp —— PDF 解析器 + 保版式页面渲染器实现
//
// 本文件引入的头文件及其提供的【宏 / 类型 / 函数】:
//   "Pdf.h"           —— Pdf 类声明、PdfFontPicker 类型
//   <GfxRenderer.h>   —— GfxRenderer(drawText/fillRect/drawPixel/drawLine)、EpdFontFamily::Style
//   <HalStorage.h>    —— 全局 Storage 对象(exists/mkdir/remove/removeDir/openFileForRead)、HalFile(size/seek/read/close)
//   <InflateStream.h> —— InflateStream(FlateDecode 流式解压: init/setFill/readAtMost/deinit)
//   <JPEGDEC.h>       —— JPEGDEC(DCTDecode 图像: open/setPixelType/decode/getWidth/getHeight)、JPEGDRAW、ONE_BIT_DITHERED
//   <Logging.h>       —— LOG_ERR / LOG_INF / LOG_DBG
//   <Memory.h>        —— makeUniqueNoThrow(-fno-exceptions 下 new 会 abort, 必须走它并判空)
//   <SDCardManager.h> —— SdMan.sdTotalBytes()/sdUsedBytes()(可选: 用 __has_include 守卫,
//                        宿主测试台无此头; 供 savePageBmp 落页缓存前查 SD 剩余空间)
//   <cstring>/<cstdio>/<cstdlib> —— memcpy / snprintf / strtol-strtod
//   <string>/<vector> —— std::string / std::vector
//
// 【实现边界】只支持 PDF 的只读子集: xref 表与 xref 流、对象流(ObjStm)、FlateDecode/DCTDecode/
//   RunLengthDecode/ASCIIHexDecode、页树、内容流文字与图像与基础路径算子。不支持: 加密文档、
//   LZWDecode、CCITTFaxDecode、JBIG2Decode、透明与渐变、Type3 字形、嵌入字体字形还原(用替代字体)。
//
// 【内存纪律】见 Pdf.h 顶部说明: 一切流数据走 Source 流式拉取, 不整块进堆; 内容流一边解压一边解释。

#include "Pdf.h"

#include <Bitmap.h>          // BmpHeader —— 页缓存 BMP 的头结构
#include <BitmapHelpers.h>   // createBmpHeader / BmpRowOrder
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <InflateStream.h>
#include <JPEGDEC.h>
#include <Logging.h>
#include <Memory.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
// esp_heap_caps.h —— heap_caps_get_largest_free_block(): 查询"最大连续空闲块",
//   是判断一次大块分配能否成功的唯一可靠指标(总空闲够但碎片化时照样失败)。
//   用 __has_include 兜底: 宿主测试台没有这个头, 走 64MB 的假值分支。
#if __has_include(<esp_heap_caps.h>)
#include <esp_heap_caps.h>
#endif
// SDCardManager.h —— SdMan.sdTotalBytes()/sdUsedBytes(): 落页缓存前查 SD 剩余空间(卡满兜底)。
//   用 __has_include 守卫的理由同 esp_heap_caps.h: 宿主测试台(桌面编译)没有这个头, 也没有 SD,
//   必须能跳过整个检查分支, 否则 Pdf.cpp 在测试台编不过。
#if __has_include(<SDCardManager.h>)
// 作用: FS.h 必须【早于】SdFat.h 包含 —— SDCardManager.h 内部会拉 SdFat.h, 顺序反了会与
//   FS.h 的 File 类冲突(同款注释见 lib/hal/HalStorage.cpp:3)。
#include <FS.h>
#include <SDCardManager.h>
// 作用: millis() —— 毫秒级运行计时, 用于"刚清过旧缓存"的宽限窗判定(见 savePageBmp)。
#include <Arduino.h>
#define PDF_HAS_SD_SPACE_API 1
#endif
#include <functional>  // std::hash —— 由文件路径推导缓存目录名(pdf_<hash>)
// freertos —— uxTaskGetStackHighWaterMark(): 查当前任务栈的历史最小剩余(高水位)。
//   【为什么 PDF 要关心栈】渲染跑在 ActivityManagerRender 任务(栈仅 6KB 量级), 而本文件的
//   解析链很深(renderPage → 预解压 → collect → deref → getObjByNum → parseIndirectObject
//   → parseValue), 每层都要放若干 Obj(含 std::string + 两个 vector)。栈打穿的表现是
//   Backtrace 尾部 |<-CORRUPTED 且 panic 原因行丢失, 极难定位 —— 所以主动量、主动让路。
#if defined(ESP_PLATFORM) && __has_include(<freertos/task.h>)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif
// esp_task_wdt.h —— esp_task_wdt_status()/esp_task_wdt_reset(): 任务看门狗(TWDT, 本项目 5s)的
//   "查询是否订阅"与"喂狗"。全文件扫描(rebuildByScan / locateObjByScan)必须自己喂, 否则打开
//   大 PDF 会 TWDT reboot(见 feedWatchdog 注释)。用同样的 __has_include 兜底宿主测试台。
#if defined(ESP_PLATFORM) && __has_include(<esp_task_wdt.h>)
#include <esp_task_wdt.h>
#endif
#include <string>
#include <utility>
#include <vector>

namespace {

// 日志标签(与其它模块一致的 3~4 字符风格)。
constexpr const char* kTag = "PDF";

// 词法/解析缓冲: 512B 既能装下绝大多数对象, 又远小于堆分配门槛。
constexpr int kLexBufSize = 512;

// 一页最多解释多少个内容流算子 —— 防御死循环/超大页面导致看门狗超时。
//   [2026-09-09] 漫画 PDF 单页算子可达几十万(每个色块/气泡 = 数十个 m/l/c/f 路径算子),
//   原 200000 会在首页触顶并把整页从中间截断(日志 "operator limit reached"); 抬到 1M。
constexpr uint32_t kMaxOperators = 1000000;
// 单页内容流解码时间预算(毫秒): 超过即判定为"病态页"并截断降级, 防止卡死 174s。
//   正常页 <1s 解完, 8s 足够; 真正需要更久的页(百万算子且画面不可见)本渲染器也救不回来。
constexpr uint32_t kMaxPageDecodeMs = 8000;

// ============================ 内存查询 ============================
// 【为什么要有这两个查询】ESP32 编译时关了异常(-fno-exceptions), operator new 分配失败会
//   __cxa_throw → std::terminate → abort() → 整机重启。任何"可能变大的分配"在动手前
//   必须先问一句"堆里装得下吗", 装不下就走降级路径(跳过该对象/该流), 而不是重启。

// 【作用】查询单块分配能拿到的最大连续字节数(总空闲够但碎片化时照样分配失败, 故只能看这个)。
// 【入参】无。【返回值】size_t —— 字节数(宿主测试台恒返回 64MB)。
static size_t largestFreeBlock() {
#if __has_include(<esp_heap_caps.h>)
  return heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
#else
  return 64u * 1024u * 1024u;  // 宿主测试台: 假装堆很充裕
#endif
}

// 【作用】查询堆的总空闲字节数。vector 扩容的瞬间【旧块还没释放】(拷贝完才放), 峰值要
//   同时容纳新旧两块 —— 只看最大连续块会漏掉这笔账, 必须再用总空闲兜底。
// 【入参】无。【返回值】size_t —— 字节数(宿主测试台恒返回 64MB)。
static size_t totalFreeHeap() {
#if __has_include(<esp_heap_caps.h>)
  return heap_caps_get_free_size(MALLOC_CAP_8BIT);
#else
  return 64u * 1024u * 1024u;  // 宿主测试台: 假装堆很充裕
#endif
}

// 【作用】查询当前任务栈的【历史最小剩余字节数】(高水位)。
//   【为什么用它而不是"当前剩余"】高水位是"从任务启动至今最危险的那一刻", 比瞬时值保守 ——
//   用它判断"还能不能安全再进一层深递归"才不会在偶发深页上翻车。
// 【入参】无。【返回值】size_t —— 剩余栈字节数(宿主测试台恒返回 1MB)。
static size_t freeStackBytes() {
#if defined(ESP_PLATFORM) && __has_include(<freertos/task.h>)
  // 作用: uxTaskGetStackHighWaterMark(nullptr) —— 返回历史最小剩余【字】(StackType_t,
  //       ESP32 上为 4 字节), 故乘 sizeof(StackType_t) 换算成字节。nullptr = 查调用者所在任务。
  return static_cast<size_t>(uxTaskGetStackHighWaterMark(nullptr)) * sizeof(StackType_t);
#else
  return 1024u * 1024u;  // 宿主测试台: 假装栈很充裕
#endif
}

// 【作用】喂一次任务看门狗(TWDT, 本项目 5s 超时 —— 超时即 abort() 整机重启)。
//   【为什么 PDF 必须自己喂】xref 截断/缺失时的兜底是【全文件扫描】: rebuildByScan 与
//   locateObjByScan 都按 4KB 分块把整个文件读一遍(50MB 文件 = 12800 次读, 实测 10 秒量级)。
//   而这条路径跑在 Activity::onEnter(ReaderActivity::loadPdf), 即 **loopTask** ——
//   不是 ActivityManagerRender 任务。loopTask 一旦被同步阻塞, 就回不到 Arduino loop() 里喂狗,
//   5s 后必被 TWDT 判定饿死。实机症状:
//     E (xxxxx) task_wdt: Task watchdog got triggered. ... - loopTask (CPU 1)
//     CPU 1 当前 running 是 IDLE1 —— 说明 loopTask 在等 SD I/O(阻塞), 而非死循环占 CPU。
//   故扫描循环只能自己喂。喂狗只作用于【调用者所在任务】, 在这里正是被卡住的 loopTask。
// 【入参】无。【返回值】无。
static void feedWatchdog() {
#if defined(ESP_PLATFORM) && __has_include(<esp_task_wdt.h>)
  // 作用: esp_task_wdt_status(nullptr) —— 查【当前任务】是否已订阅 TWDT(返回 ESP_OK 才是订阅了)。
  //       未订阅时调 reset 会返回 ESP_ERR_NOT_FOUND(无害但无意义), 故先判再喂。
  //       与 src/util/TaskWatchdog.h 的 resetTaskWatchdogIfSubscribed() 同款语义 —— 本文件不
  //       直接 include 它, 是因为 lib/ 不该反向依赖 src/(且宿主测试台没有这些头)。
  if (esp_task_wdt_status(nullptr) == ESP_OK) {
    esp_task_wdt_reset();
  }
#endif
}

// =====================================================================
// 1. PDF 对象模型
// =====================================================================

// PDF 的 10 种对象类型(ISO 32000-1 Table 2)。Stream 是"字典 + 二进制数据", 数据本身不入内存,
//   只记它在文件里的绝对偏移与长度, 需要时再按需拉取。
enum class ObjType : uint8_t { Null, Bool, Int, Real, Str, Name, Array, Dict, Stream, Ref };

struct Obj {
  ObjType type = ObjType::Null;
  bool b = false;      // Bool
  double num = 0;      // Int / Real
  std::string str;     // Str(原始字节, 可能是二进制) / Name(不含前导 '/')
  std::vector<Obj> arr;                        // Array
  std::vector<std::pair<std::string, Obj>> dict;  // Dict / Stream 的字典部分
  uint32_t refNum = 0;   // Ref: 目标对象号
  uint16_t refGen = 0;   // Ref: 目标代号
  int64_t streamOff = -1;  // Stream: 数据区在文件中的绝对偏移
  uint32_t streamLen = 0;  // Stream: 数据区字节数

  // 【作用】在字典(含 Stream 的字典部分)里按键取值。
  // 【入参】key —— 键名(不含前导 '/', 如 "Type")。
  // 【返回值】const Obj* —— 找到返回指针; 不是字典或键不存在返回 nullptr。
  const Obj* find(const char* key) const {
    if (type != ObjType::Dict && type != ObjType::Stream) {
      return nullptr;
    }
    for (const auto& kv : dict) {
      if (kv.first == key) {
        return &kv.second;
      }
    }
    return nullptr;
  }
};

// 【作用】把对象当数字取(Real/Int 直接返回, 其它返回默认值)。
// 【入参】o —— 对象; def —— 非数字时的返回值。
// 【返回值】double —— 数值。
double asNum(const Obj& o, double def) {
  return (o.type == ObjType::Int || o.type == ObjType::Real) ? o.num : def;
}

// =====================================================================
// 2. 字节源(Source): 屏蔽"原始 / Flate / 行程 / 十六进制"等编码差异
// =====================================================================

// 【作用】统一的数据源接口: 每次调用吐出"已完全解码"的若干字节。
//   read() 返回值: >0 实际字节数; 0 正常结束; <0 出错。
class Source {
 public:
  virtual ~Source() = default;
  virtual int read(uint8_t* dst, int maxLen) = 0;
};

// 【作用】从 SD 文件的 [start, start+len) 区间原样读字节(未压缩流 / DCTDecode 的 JPEG 数据)。
class FileRangeSource final : public Source {
 public:
  // 【入参】f —— 已打开的只读文件句柄; start —— 区间起点(绝对偏移); len —— 区间字节数。
  FileRangeSource(HalFile* f, int64_t start, uint32_t len) : f_(f), start_(start), len_(len) {}
  int read(uint8_t* dst, int maxLen) override {
    if (pos_ >= len_ || f_ == nullptr) {
      return 0;
    }
    int want = static_cast<int>(len_ - pos_);
    if (want > maxLen) {
      want = maxLen;
    }
    // 作用: HalFile::seek(pos) —— 把读指针移到绝对偏移 pos; 每次读前重定位, 因为同一个
    //       HalFile 可能被解析器其它逻辑移动过(本类不独占句柄)。
    if (!f_->seek(static_cast<size_t>(start_ + pos_))) {
      return -1;
    }
    const int got = f_->read(dst, static_cast<size_t>(want));
    if (got <= 0) {
      return -1;
    }
    pos_ += static_cast<uint32_t>(got);
    return got;
  }

 private:
  HalFile* f_;
  int64_t start_;
  uint32_t len_;
  uint32_t pos_ = 0;
};

// 当前渲染页的"Flate 流 → SD 预解压临时文件"映射(renderPage 的预解压实阶段写入,
// 解释阶段 FlateSource 优先从它读, 见 preDecompressPageStreams)。渲染单线程且同一
// 时刻只有一页在解释, 用文件内静态指针最省事 —— 免得把 Impl 引用穿透每个构造点。
std::vector<std::pair<uint32_t, std::string>>* g_flateTemps = nullptr;

// 同上, 但是"ObjStm 对象号 → SD 预解压临时文件"映射(整个对象流解压后的裸字节)。
//   【为什么 ObjStm 也要预解压】碎片堆下 ObjStm 的堆缓冲被 largest-16KB 上限截断
//   (实测 p4 的 objstm 545 解压后 ~45KB, 30.9KB 堆只装下 14.3KB), 落在尾部的对象
//   (常是 /Resources /Font)取不到 → 整页字体退化/丢字。SD 临时文件没有大小上限。
std::vector<std::pair<uint32_t, std::string>>* g_objStmTemps = nullptr;

// 预解压实阶段(collectFlateStreams 走对象图)置 true: loadFromObjStm 把触碰过的
// 对象流号记进 Impl::touchedObjStms, 供预解压阶段逐个导出。
bool g_recordObjStms = false;

// 【作用】FlateDecode 流式解压源: 用 InflateStream 的 fill 回调按需从文件区间取压缩数据,
//         解压后的字节直接交给调用方, 全程不需要把整个流读进内存(解压后可达 MB 级)。
// 【三级模式】(按顺序降级, 哪级成功用哪级)
//   · SD 预解压临时文件: 堆碎片化时 renderPage 预先把整页 Flate 流借帧缓冲解压到 SD,
//     本源直接顺序读临时文件 —— 零堆、任意流大小都装得下(正路之外的保险)。
//   · 流式: InflateStream 内部分配 32KB 滑窗以支持任意大小流(堆健康时的正路)。
//   · one-shot: 堆碎片化到放不下 32KB 滑窗时(实测实机 largest=30.9KB 触发过),
//     改用【无滑窗】的 one-shot 解压 —— 把整个流一次性解压进一个按堆实况自适应的
//     nothrow 缓冲, 后续 read 全部从缓冲 memcpy。内容流/Form 流通常只有几 KB, 绝大多数
//     页面都能被救回; 流比缓冲大时本源 init 失败, 调用方降级为跳过该流(不崩溃)。
class FlateSource final : public Source {
 public:
  FlateSource(HalFile* f, int64_t start, uint32_t len) : f_(f), start_(start), len_(len) {}

  ~FlateSource() override {
    st_.deinit();
    if (tempFile_.isOpen()) {
      tempFile_.close();
    }
  }

  // 【作用】初始化解压器: ① SD 预解压临时文件 → ② 流式(32KB 滑窗) → ③ one-shot 降级。
  // 【入参】无。【返回值】bool —— true=就绪; false=三级全失败(调用方应跳过该流)。
  // 【日志】②③ 的每一处失败都带堆实况(largest/free)打 INF 级日志 —— 实机排查
  //         "零算子/整页空白"时, 靠这些数字定位是哪一级、差多少。
  bool init() {
    // ---- ① 预解压的 SD 临时文件(键 = 流数据区在 PDF 文件内的绝对偏移, 天然唯一) ----
    if (g_flateTemps != nullptr) {
      for (const auto& kv : *g_flateTemps) {
        if (kv.first == static_cast<uint32_t>(start_)) {
          if (Storage.openFileForRead(kTag, kv.second, tempFile_)) {
            tempMode_ = true;
            LOG_DBG(kTag, "flate: stream off=%u served from SD temp", (unsigned)start_);
            return true;
          }
          break;  // 打不开(被清掉了?): 落回 ②③
        }
      }
    }
    // ---- ② 流式 ----
    if (st_.init(true)) {
      streaming_ = true;
      st_.setFill(&FlateSource::fill, this);
      // PDF 的 FlateDecode 按规范(PDF 32000-1:2008 7.4.4)就是 zlib 包装(RFC 1950,
      // 0x78 xx 开头)。InflateStream 默认按 raw deflate 解, 不声明会第一个字节就
      // 解不动 → read 恒返 0(实机 2026-09-07: 5/5 流导出 0 字节全因漏了这一句;
      // host stub 的 zlib 自动识别头把它掩盖了)。
      st_.setZlibWrapped();
      return true;
    }
    // ---- ③ one-shot 降级: 无滑窗, 只需 ~9KB state ----
    if (!st_.init(false)) {
      LOG_INF(kTag, "flate: state alloc failed, need ~9KB largest=%u free=%u",
              static_cast<unsigned>(largestFreeBlock()), static_cast<unsigned>(totalFreeHeap()));
      return false;
    }
    st_.setFill(&FlateSource::fill, this);
    st_.setZlibWrapped();  // 同上: FlateDecode = zlib 包装, 必须显式声明
    // 自适应缓冲: 余量从宽到紧多档尝试。余量是留给解释器的(token/字符串/图像行缓冲),
    // 但小内容流根本用不了多少 —— 1.6KB 的流 2KB 缓冲就够, 不在 4KB 下限一刀切
    // (曾经 12KB 余量 + 4KB 下限的组合, 在实机 largest~15KB 时把小流也拒了)。
    static const size_t kGuards[] = {8u * 1024u, 5u * 1024u, 3u * 1024u, 1u * 1024u};
    size_t cap = 0;
    for (const size_t guard : kGuards) {
      const size_t largest = largestFreeBlock();
      if (largest <= guard) {
        continue;
      }
      const size_t want = largest - guard;
      cap = (want > 48u * 1024u) ? 48u * 1024u : want;
      if (cap < 1u * 1024u) {
        continue;
      }
      oneshot_ = makeUniqueNoThrow<uint8_t[]>(cap);
      if (oneshot_ != nullptr) {
        break;
      }
    }
    if (oneshot_ == nullptr) {
      LOG_INF(kTag, "flate: one-shot buffer alloc failed, largest=%u free=%u streamLen=%u",
              static_cast<unsigned>(largestFreeBlock()), static_cast<unsigned>(totalFreeHeap()),
              static_cast<unsigned>(len_));
      return false;
    }
    // 整流解压进缓冲(tinfl one-shot: 回溯引用直接在输出缓冲内解析, 不需要滑窗)。
    //   每次调用必须传 oneshot_+total, 保证输出连续 —— tinfl 非环绕模式的前提。
    size_t total = 0;
    bool done = false;
    InflateStream::Status st = InflateStream::Status::Ok;
    while (total < cap) {
      size_t produced = 0;
      st = st_.readAtMost(oneshot_.get() + total, cap - total, &produced);
      total += produced;
      if (st == InflateStream::Status::Done) {
        done = true;
        break;
      }
      if (st == InflateStream::Status::Error || produced == 0) {
        break;  // 流损坏 / 无进展
      }
    }
    if (!done) {
      // 流比缓冲大 或 解压出错。更小的缓冲只会更装不下, 直接放弃(调用方跳过该流)。
      LOG_INF(kTag, "flate: one-shot cap=%u%s streamLen=%u largest=%u",
              static_cast<unsigned>(cap), (st == InflateStream::Status::Error) ? " decompress-error" : "",
              static_cast<unsigned>(len_), static_cast<unsigned>(largestFreeBlock()));
      return false;
    }
    oneshotLen_ = static_cast<uint32_t>(total);
    oneshotPos_ = 0;
    streaming_ = false;
    return true;
  }

  int read(uint8_t* dst, int maxLen) override {
    if (tempMode_) {
      // SD 预解压临时文件: 顺序读(HalFile 内部维护文件位置), 读到尾返回 0 即 EOF。
      if (!tempFile_.isOpen()) {
        return 0;
      }
      const int n = tempFile_.read(dst, static_cast<size_t>(maxLen));
      return (n > 0) ? n : 0;
    }
    if (!streaming_) {
      // one-shot: 从已解压缓冲顺序拷贝。
      if (oneshotPos_ >= oneshotLen_) {
        return 0;  // EOF
      }
      int n = static_cast<int>(oneshotLen_ - oneshotPos_);
      if (n > maxLen) {
        n = maxLen;
      }
      memcpy(dst, oneshot_.get() + oneshotPos_, static_cast<size_t>(n));
      oneshotPos_ += static_cast<uint32_t>(n);
      return n;
    }
    // 流式: readAtMost 在"输出缓冲填满"时返回 Ok, 在流结束且本次没产出时返回 Done。
    //   这里最多重试 4 次以跳过 0 产出的 Ok, 避免调用方误判成 EOF。
    for (int attempt = 0; attempt < 4; ++attempt) {
      size_t produced = 0;
      const InflateStream::Status st = st_.readAtMost(dst, static_cast<size_t>(maxLen), &produced);
      if (produced > 0) {
        return static_cast<int>(produced);
      }
      if (st == InflateStream::Status::Done) {
        return 0;
      }
      if (st == InflateStream::Status::Error) {
        return -1;
      }
    }
    return 0;
  }

  // 【作用】查询本源是否由 SD 预解压临时文件供数(零堆、无大小上限)。
  // 【入参】无。【返回值】bool —— true=SD 供数。readStreamToString 据此放宽预算
  //         (SD 模式峰值只有最终字符串一块, 不再是"缓冲+字符串"两块)。
  bool isSdBacked() const { return tempMode_; }

 private:
  // 【作用】InflateStream 的输入回调: 从文件区间取下一块压缩数据并把指针交给解压器。
  // 【入参】c —— FlateSource 自身; data —— 出参, 指向本次可用数据。
  // 【返回值】size_t —— 可用字节数; 0 表示输入结束。
  static size_t fill(void* c, const uint8_t** data) {
    auto* self = static_cast<FlateSource*>(c);
    *data = nullptr;
    if (self->pos_ >= self->len_ || self->f_ == nullptr) {
      return 0;
    }
    uint32_t want = self->len_ - self->pos_;
    if (want > sizeof(self->inbuf_)) {
      want = sizeof(self->inbuf_);
    }
    if (!self->f_->seek(static_cast<size_t>(self->start_ + self->pos_))) {
      return 0;
    }
    const int got = self->f_->read(self->inbuf_, static_cast<size_t>(want));
    if (got <= 0) {
      return 0;
    }
    self->pos_ += static_cast<uint32_t>(got);
    *data = self->inbuf_;
    return static_cast<size_t>(got);
  }

  HalFile* f_;
  int64_t start_;
  uint32_t len_;
  uint32_t pos_ = 0;
  bool tempMode_ = false;                      // true=从 SD 预解压临时文件顺序读
  HalFile tempFile_;                            // tempMode_ 时的临时文件句柄(只读)
  bool streaming_ = false;                      // true=流式(32KB 滑窗); false=one-shot 缓冲
  std::unique_ptr<uint8_t[]> oneshot_;           // one-shot 降级时的整流解压缓冲
  uint32_t oneshotLen_ = 0;                     // 解压后的总字节数
  uint32_t oneshotPos_ = 0;                     // 已拷贝给调用方的字节数
  uint8_t inbuf_[512];  // 输入chunk: 512B 足够喂饱 tinfl, 又不占堆
  InflateStream st_;
};

// =====================================================================
// 3. 词法分析: 带 1 字节回退的缓冲读取 + Token 级解析
// =====================================================================

// 【作用】在 Source 之上提供带缓冲的逐字节读取与"窥视"(peek), 解析器的所有字符级判断都靠它。
class Lexer {
 public:
  explicit Lexer(Source* s) : src_(s) {}

  // 【作用】取下一个字节(消费掉)。
  // 【入参】无。【返回值】int —— 0..255 的字节值; -1=结束或出错。
  int get() {
    if (pos_ < len_) {
      ++consumed_;
      return buf_[pos_++];
    }
    if (!refill()) {
      return -1;
    }
    ++consumed_;
    return buf_[pos_++];
  }

  // 【作用】取"已消费的字节数"(相对 Source 起点)。
  //   【为什么需要】解析 stream 时要记下数据区在文件中的绝对偏移, 而 Lexer 有 512B 预读缓冲,
  //   文件句柄的实际位置已经跑到缓冲末尾去了, 只有自己计数才能得到"逻辑读位置"。
  // 【入参】无。【返回值】int64_t —— 已消费字节数。
  int64_t tell() const { return consumed_; }

  // 【作用】窥视下一个字节(不消费)。
  // 【入参】无。【返回值】int —— 0..255; -1=结束或出错。
  int peek() {
    if (pos_ < len_) {
      return buf_[pos_];
    }
    if (!refill()) {
      return -1;
    }
    return buf_[pos_];
  }

  // 【作用】判断当前读位置是否还有数据(用于区分"字典结束于 EOF"与"结束于 >>")。
  // 【入参】无。【返回值】bool —— true=还有数据。
  bool hasMore() { return peek() >= 0; }

 private:
  // 【作用】从 Source 再拉一块数据填缓冲。
  // 【返回值】bool —— true=取到至少 1 字节。
  bool refill() {
    const int n = src_->read(buf_, kLexBufSize);
    if (n <= 0) {
      len_ = 0;
      pos_ = 0;
      return false;
    }
    len_ = n;
    pos_ = 0;
    return true;
  }

  Source* src_;
  uint8_t buf_[kLexBufSize];
  int len_ = 0;
  int pos_ = 0;
  int64_t consumed_ = 0;
};

// Token 种类。PDF 语法里 `<<` 是字典开始、`>>` 是结束, 必须和单个 `<`(十六进制串)区分开。
enum class Tok : uint8_t { End, Number, Name, Str, DictOpen, DictClose, ArrOpen, ArrClose, Keyword };

// 【作用】把字节流转成 Token 流, 并支持【一个 Token 的回退】。
//   【为什么必须能回退】"12 0 R" 是间接引用, 但解析到 "12" 时并不知道后面是不是 "0 R";
//   必须把 "0" 和 "R" 读进来才知道, 而它们一旦被读走就要能退回给下一次解析。
class Tokenizer {
 public:
  explicit Tokenizer(Lexer& lx) : lx_(lx) {}

  // 【作用】取下一个 Token。
  // 【入参】kind —— 出参, Token 种类; text —— 出参, Token 文本
  //        (Number 是数字原文、Name 不含前导 '/'、Str 是解码后的原始字节、Keyword 是原文)。
  // 【返回值】bool —— true=取到; false=流结束。
  bool next(Tok& kind, std::string& text) {
    if (!pb_.empty()) {
      const auto& back = pb_.back();
      kind = back.first;
      text = back.second;
      pb_.pop_back();
      return true;
    }
    skipWhite();
    const int c = lx_.get();
    if (c < 0) {
      kind = Tok::End;
      text.clear();
      return false;
    }
    switch (c) {
      case '/':
        kind = Tok::Name;
        text = readName();
        return true;
      case '(':
        kind = Tok::Str;
        text = readLiteralString();
        return true;
      case '<': {
        const int c2 = lx_.peek();
        if (c2 == '<') {
          lx_.get();
          kind = Tok::DictOpen;
          text.clear();
          return true;
        }
        kind = Tok::Str;
        text = readHexString();
        return true;
      }
      case '>':
        if (lx_.peek() == '>') {
          lx_.get();
          kind = Tok::DictClose;
          text.clear();
          return true;
        }
        kind = Tok::End;
        return false;
      case '[':
        kind = Tok::ArrOpen;
        text.clear();
        return true;
      case ']':
        kind = Tok::ArrClose;
        text.clear();
        return true;
      default:
        break;
    }
    if (isNumStart(c)) {
      kind = Tok::Number;
      text = readRegularRun(c);
      return true;
    }
    if (isRegular(c)) {
      kind = Tok::Keyword;
      text = readRegularRun(c);
      return true;
    }
    // 其它分隔符(如 ')' '{' '}')当作结束, 防止解析死循环。
    kind = Tok::End;
    text.clear();
    return false;
  }

  // 【作用】把刚取到的 Token 退回, 下次 next() 会先把它吐出来(后进先出)。
  //   【为什么用栈而不是单个槽位】判定间接引用 "12 0 R" 时必须多读两个 Token 才能确认,
  //   若判定失败(那只是普通数字)就得把两个 Token 都退回去, 单槽位存不下。
  // 【入参】kind/text —— 要退回的 Token。【返回值】无。
  void pushBack(Tok kind, const std::string& text) { pb_.emplace_back(kind, text); }

  // 【作用】取"已消费字节数"(相对 Source 起点), 供解析 stream 时算数据区绝对偏移。
  // 【入参】无。【返回值】int64_t —— 已消费字节数。
  int64_t tell() const { return lx_.tell(); }

 private:
  static bool isWhite(int c) { return c == 0 || c == 9 || c == 10 || c == 12 || c == 13 || c == 32; }
  static bool isDelim(int c) {
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{' || c == '}' ||
           c == '/' || c == '%';
  }
  static bool isRegular(int c) { return c >= 0 && !isWhite(c) && !isDelim(c); }
  static bool isNumStart(int c) {
    return (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
  }

  // 【作用】跳过空白与 PDF 注释(以 '%' 开头到行尾)。
  void skipWhite() {
    for (;;) {
      const int c = lx_.peek();
      if (c < 0) {
        return;
      }
      if (isWhite(c)) {
        lx_.get();
        continue;
      }
      if (c == '%') {
        while (lx_.peek() >= 0 && lx_.peek() != 10 && lx_.peek() != 13) {
          lx_.get();
        }
        continue;
      }
      return;
    }
  }

  // 【作用】读名字对象: 到分隔符/空白为止; 支持 "#41" 形式的十六进制转义。
  std::string readName() {
    std::string out;
    while (lx_.peek() >= 0 && isRegular(lx_.peek())) {
      const int c = lx_.get();
      if (c == '#') {
        const int h1 = lx_.peek();
        if (h1 >= 0) {
          lx_.get();
          const int h2 = lx_.peek();
          if (h2 >= 0) {
            lx_.get();
            out.push_back(static_cast<char>((hexVal(h1) << 4) | hexVal(h2)));
            continue;
          }
          out.push_back(static_cast<char>(c));
          out.push_back(static_cast<char>(h1));
          continue;
        }
      }
      out.push_back(static_cast<char>(c));
    }
    return out;
  }

  // 【作用】读括号字符串: 处理 '\' 转义与括号嵌套平衡。
  std::string readLiteralString() {
    std::string out;
    int depth = 1;
    while (lx_.peek() >= 0) {
      const int c = lx_.get();
      if (c == '\\') {
        const int n = lx_.get();
        if (n < 0) {
          break;
        }
        switch (n) {
          case 'n': out.push_back('\n'); break;
          case 'r': out.push_back('\r'); break;
          case 't': out.push_back('\t'); break;
          case 'b': out.push_back('\b'); break;
          case 'f': out.push_back('\f'); break;
          case '(': out.push_back('('); break;
          case ')': out.push_back(')'); break;
          case '\\': out.push_back('\\'); break;
          case 10: break;   // 行继续符: 忽略
          case 13:
            if (lx_.peek() == 10) {
              lx_.get();
            }
            break;
          default:
            if (n >= '0' && n <= '7') {
              int v = n - '0';
              for (int i = 0; i < 2; ++i) {
                const int d = lx_.peek();
                if (d >= '0' && d <= '7') {
                  lx_.get();
                  v = v * 8 + (d - '0');
                }
              }
              out.push_back(static_cast<char>(v & 0xFF));
            } else {
              out.push_back(static_cast<char>(n));
            }
            break;
        }
        continue;
      }
      if (c == '(') {
        ++depth;
      } else if (c == ')') {
        if (--depth == 0) {
          break;
        }
      }
      out.push_back(static_cast<char>(c));
    }
    return out;
  }

  // 【作用】读十六进制字符串 <48656C6C6F>, 奇数位补 0。
  std::string readHexString() {
    std::string out;
    int hi = -1;
    while (lx_.peek() >= 0 && lx_.peek() != '>') {
      const int c = lx_.get();
      const int v = hexVal(c);
      if (v < 0) {
        continue;
      }
      if (hi < 0) {
        hi = v;
      } else {
        out.push_back(static_cast<char>((hi << 4) | v));
        hi = -1;
      }
    }
    if (hi >= 0) {
      out.push_back(static_cast<char>(hi << 4));
    }
    if (lx_.peek() == '>') {
      lx_.get();
    }
    return out;
  }

  static int hexVal(int c) {
    if (c >= '0' && c <= '9') {
      return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
      return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
      return c - 'A' + 10;
    }
    return -1;
  }

  std::string readRegularRun(int first) {
    std::string out;
    out.push_back(static_cast<char>(first));
    while (lx_.peek() >= 0 && isRegular(lx_.peek())) {
      out.push_back(static_cast<char>(lx_.get()));
    }
    return out;
  }

  Lexer& lx_;
  std::vector<std::pair<Tok, std::string>> pb_;  // 回退栈(元素数恒 <= 2)
};

// =====================================================================
// 4. 文字编码: PDF 字符码 → Unicode → UTF-8
// =====================================================================

// 【作用】把一个 Unicode 码点编码成 UTF-8 追加到 out(本项目渲染器按 UTF-8 取字)。
// 【入参】out —— 目标串; cp —— Unicode 码点。
// 【返回值】无。
void appendUtf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

// WinAnsiEncoding(CP1252) 0x80-0xFF 段到 Unicode 的映射。
// 【为什么只写这一段】0x00-0x7F 与 ASCII 完全一致, 无需查表。
// 【为什么 WinAnsi 用作默认】PDF 里简单字体(非嵌入的 Helvetica/Times/Courier)绝大多数用
//   WinAnsiEncoding; StandardEncoding / MacRomanEncoding 的差异主要在少量标点上, 本项目以
//   "能读懂"为目标, 统一按 WinAnsi 处理(同一取舍在多数轻量 PDF 解析器中也这么做)。
//   值为 0 的槽位表示"该码位未定义", 回退成 cp 本身(通常是引号类字符)。
const uint16_t kWinAnsiHigh[128] = {
    0x20AC, 0x0000, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,  // 80
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x0000, 0x017D, 0x0000,  // 88
    0x0000, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,  // 90
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x0000, 0x017E, 0x0178,  // 98
    0x00A0, 0x00A1, 0x00A2, 0x00A3, 0x00A4, 0x00A5, 0x00A6, 0x00A7,  // A0
    0x00A8, 0x00A9, 0x00AA, 0x00AB, 0x00AC, 0x00AD, 0x00AE, 0x00AF,  // A8
    0x00B0, 0x00B1, 0x00B2, 0x00B3, 0x00B4, 0x00B5, 0x00B6, 0x00B7,  // B0
    0x00B8, 0x00B9, 0x00BA, 0x00BB, 0x00BC, 0x00BD, 0x00BE, 0x00BF,  // B8
    0x00C0, 0x00C1, 0x00C2, 0x00C3, 0x00C4, 0x00C5, 0x00C6, 0x00C7,  // C0
    0x00C8, 0x00C9, 0x00CA, 0x00CB, 0x00CC, 0x00CD, 0x00CE, 0x00CF,  // C8
    0x00D0, 0x00D1, 0x00D2, 0x00D3, 0x00D4, 0x00D5, 0x00D6, 0x00D7,  // D0
    0x00D8, 0x00D9, 0x00DA, 0x00DB, 0x00DC, 0x00DD, 0x00DE, 0x00DF,  // D8
    0x00E0, 0x00E1, 0x00E2, 0x00E3, 0x00E4, 0x00E5, 0x00E6, 0x00E7,  // E0
    0x00E8, 0x00E9, 0x00EA, 0x00EB, 0x00EC, 0x00ED, 0x00EE, 0x00EF,  // E8
    0x00F0, 0x00F1, 0x00F2, 0x00F3, 0x00F4, 0x00F5, 0x00F6, 0x00F7,  // F0
    0x00F8, 0x00F9, 0x00FA, 0x00FB, 0x00FC, 0x00FD, 0x00FE, 0x00FF,  // F8
};

// 【作用】字体的字符码→Unicode 映射表(来自 /ToUnicode CMap)。
//   只存"单码映射"(bfchar 与长度为 1 的 bfrange), 已足够覆盖拉丁文本与多数 CJK 子集字体。
struct CodeMap {
  std::vector<std::pair<uint32_t, uint32_t>> map;  // (字符码, Unicode)

  // 【作用】查表。
  // 【入参】code —— PDF 字符码(单字节字体 0..255, Identity 字体是 2 字节 CID)。
  // 【返回值】uint32_t —— 对应 Unicode; 未命中返回 0xFFFFFFFF。
  uint32_t lookup(uint32_t code) const {
    for (const auto& kv : map) {
      if (kv.first == code) {
        return kv.second;
      }
    }
    return 0xFFFFFFFFu;
  }
};

}  // namespace

// =====================================================================
// 5. Impl: 解析器的全部状态
// =====================================================================

struct Pdf::Impl {
  std::string path;
  std::string cacheDir;
  std::string cachePath;
  bool loaded = false;
  // mutable: renderPage() 是 const 方法, 但渲染失败原因(如"堆碎片化导致解压不可用")要能写进来。
  mutable const char* lastError = nullptr;
  // [2026-09-09] 最近一次 renderPage 是否"降级渲染"(内容流没解开, 只画出残余内容)。
  //   mutable 理由同 lastError: 由 const 的 renderPage 写入, 由 const 的 lastPageDegraded() 读出。
  //   置位点见 runOneStream()(FlateSource 三级全败时); 每页 renderPage 开头清零。
  mutable bool lastPageDegraded = false;

  // [2026-09-07] JPEG 解码对象池: JPEGDEC 实例含 ~17.6KB 内联缓冲(usHuffAC 8KB +
  //   usUnalignedPixels 4KB + Huffman/MCU 表), 堆碎片化时(largest 可能跌到 <17KB)每页现 new 必失败
  //   → 整页 JPEG 画不出、页面空白。故在 renderPage 入口(堆最整)一次性分配, 跨整本文档所有页复用,
  //   impl_ 生命周期=文档, 分配成功后永不释放。
  std::unique_ptr<JPEGDEC> jpegPool_;

  std::vector<uint32_t> pageObjNums;  // 页对象号(按页序, 上限 kMaxPages 见 walkPageTree)
  std::string title;
  std::string author;

  // xref 条目。两种存放位置: 普通对象(type 1, 有文件偏移) / 位于对象流(type 2, 有对象流号+下标)。
  //   ⚠️ 必须压到 8 字节/条, 不能按字段平铺(那会被对齐成 16 字节):
  //   e39p1 无 PSRAM, DRAM 只有 ~300KB, 而十几 MB 的 PDF 常有上万甚至几万个对象 ——
  //   16 字节/条时 2 万条就是 320KB, vector 扩容必然 bad_alloc → abort(实测崩溃点)。
  //   位布局(bit31 是类型标志):
  //     type1(普通对象): bits[30:0] = 文件偏移        → 支持 1GB 以内的 PDF
  //     type2(对象流内):  bits[30:15] = 对象流对象号  → 支持 65535 以内的对象号
  //                      bits[14:3]  = 流内下标      → 支持 4095 以内的下标
  struct XrefEnt {
    uint32_t num;   // 对象号(排序键 / 二分查找键)
    uint32_t bits;  // 见上: 偏移 或 (对象流号 + 下标), bit31 = 是否为对象流内对象

    bool inStream() const { return (bits & 0x80000000u) != 0; }
    uint32_t off() const { return bits & 0x7FFFFFFFu; }
    uint32_t objStm() const { return (bits >> 15) & 0xFFFFu; }
    uint16_t idx() const { return static_cast<uint16_t>((bits >> 3) & 0x0FFFu); }

    // 【作用】构造"普通文件对象"条目。【入参】num —— 对象号; off —— 文件绝对偏移。
    // 【返回值】XrefEnt —— 编码后的条目(偏移越界时返回 inStream()==false 且 off 被截断, 由调用方丢弃)。
    static XrefEnt makeFile(uint32_t num, uint32_t off) { return XrefEnt{num, off & 0x7FFFFFFFu}; }
    // 【作用】构造"对象流内对象"条目。
    // 【入参】num —— 对象号; objStm —— 所在对象流的对象号; idx —— 流内下标(0 起)。
    // 【返回值】XrefEnt —— 编码后的条目。
    static XrefEnt makeStream(uint32_t num, uint32_t objStm, uint16_t idx) {
      return XrefEnt{num, 0x80000000u | ((objStm & 0xFFFFu) << 15) | ((static_cast<uint32_t>(idx) & 0xFFFu) << 3)};
    }
    // 【作用】该条目的编码是否装得下(偏移 >= 2GB、对象号 > 65535、下标 > 4095 的极端对象直接放弃)。
    static bool encodableFile(uint32_t off) { return off < 0x80000000u; }
    static bool encodableStream(uint32_t objStm, uint32_t idx) { return objStm <= 0xFFFFu && idx <= 0xFFFu; }
  };
  std::vector<XrefEnt> xref;  // 按 num 升序, 二分查找
  uint32_t rootObj = 0;
  bool xrefLimitLogged_ = false;  // xref 堆上限日志只打一次, 避免重复刷屏

  // 最近一次用到的对象流缓存(PDF 1.5+ 把大量对象塞进压缩的对象流, 每次都重解压代价太高)。
  uint32_t objStmNum = 0xFFFFFFFFu;
  // 解压后的对象流放在【定长 nothrow 缓冲】里(见 loadFromObjStm 注释):
  //   用 std::string 边读边 append 会 2 倍扩容, 无 PSRAM 时扩到几十 KB 必然 bad_alloc → abort。
  std::unique_ptr<uint8_t[]> objStmBuf;
  size_t objStmBufLen = 0;
  std::vector<uint32_t> objStmOffs;
  // 预解压实阶段(collectFlateStreams 走对象图)记录"这页用过哪些对象流"
  // (g_recordObjStms 开关控制), 供 preDecompressPageStreams 逐个导出成 SD 临时
  // 文件 —— 碎片堆下大对象流会被堆上限截断(见 g_objStmTemps 注释)。
  std::vector<uint32_t> touchedObjStms;
  // 对象流头部里的 offset 有两种"基准"(各厂商实现不一致):
  //   (a) 规范写法: 相对【解压后流起点】 → 第一个 offset 恒 >= /First;
  //   (b) 野写法:   相对【对象数据区起点】 → 第一个 offset 恒为 0, 取值时要 +/First。
  //   这里按首个 offset 与 /First 的关系自动判定, 见 loadFromObjStm()。
  uint32_t objStmBase = 0;

  // [2026-09-10] scanAndCountProgressiveImages() 扫描结果缓存(默认 0 = 未扫描或无 progressive)。
  //   调用方(PdfReaderActivity)用此决定是否显示"PDF 不支持, 请转换到 baseline"全屏提示。
  int progressiveImageCount_ = 0;

  // [2026-09-14 卡死防御] locateObjByScan 累计扫描过的文件字节数。xref 因堆紧张被截断时,
  //   每个 miss 触发一次【全文件】扫描且结果常因容量满而缓存失败(pushXrefForce) → 走页树
  //   会产生几十次全文件扫描(21MB 文件 = 数百 MB SD 读), loopTask 被同步阻塞数十分钟,
  //   看门狗被周期喂狗不复位 → 表现为"设备完全卡死"(实测: 阿衰连载 21MB, 3326/4042 条截断)。
  //   预算封顶: 累计超过 kMaxLocateScanBytes 后 locateObjByScan 直接返回 false → load 以
  //   明确错误失败("Cannot read PDF catalog/page tree"), 不再无限期冻结。
  uint64_t locateScanBytes_ = 0;

  // ---- 方法 ----
  bool openFile(HalFile& f) const { return Storage.openFileForRead(kTag, path.c_str(), f); }

  // [2026-09-10] 扫描第 1 页所有图片 XObject, 复用 jpegPool_ 流式检测 SOF marker。
  //   详见 Pdf::scanAndCountProgressiveImages() 头文件注释。
  int scanFirstPageForProgressive();

  // 【作用】按对象号查 xref(二分)。
  const XrefEnt* findXref(uint32_t num) const {
    size_t lo = 0;
    size_t hi = xref.size();
    while (lo < hi) {
      const size_t mid = (lo + hi) / 2;
      if (xref[mid].num == num) {
        return &xref[mid];
      }
      if (xref[mid].num < num) {
        lo = mid + 1;
      } else {
        hi = mid;
      }
    }
    return nullptr;
  }
};

// 后面的解析/渲染实现需要访问 Impl 的全部成员, 这里把匿名 namespace 重新打开。
namespace {

// ============================ 内存闸门 ============================
// 【为什么要有这一层】ESP32 编译时关了异常(-fno-exceptions), operator new 分配失败会
//   __cxa_throw → std::terminate → abort() → 整机重启。实测打开 14.8MB 的 PDF 就是这么崩的:
//     std::vector<XrefEnt>::push_back → __cxa_throw → abort
//   (大 PDF 对象数上万, xref 表无上限地增长, vector 扩容时堆被吃光。)
//   std::vector 内部用的是【会抛异常的】operator new, 无法改成 nothrow, 所以唯一可行的办法是:
//   在扩容【之前】先看"最大连续空闲块"够不够, 不够就放弃写入, 让上层优雅降级(少渲染几个对象
//   或报"文档过于复杂"), 而不是整机重启。
// (内存查询函数 largestFreeBlock()/totalFreeHeap() 已上移到文件顶部, FlateSource 也要用。)

constexpr size_t kMaxXrefEntries = 20000;     // 8B/条 → 上限 160KB
constexpr size_t kXrefHeapGuard = 24 * 1024;  // 留给帧缓冲刷新、对象流、字符串

// 【作用】往 xref 表安全追加一条: 扩容前先用剩余堆兜底, 到硬上限或堆不够时【返回 false】。
// 【入参】impl —— 解析状态; e —— 待写入条目。
// 【返回值】bool —— true=写入成功; false=到上限/堆不足, 调用方应停止写入(不是致命错误)。
bool pushXref(Pdf::Impl* impl, const Pdf::Impl::XrefEnt& e) {
  auto& v = impl->xref;
  if (v.size() >= kMaxXrefEntries) {
    return false;
  }
  if (v.size() == v.capacity()) {
    size_t want = v.capacity() ? v.capacity() * 2 : 1024;
    if (want > kMaxXrefEntries) {
      want = kMaxXrefEntries;
    }
    // 两个条件都要满足: ① 新块是单块连续分配 → 最大连续块要够; ② 扩容瞬间旧块还活着
    //   (拷贝完才释放), 峰值 = 新 + 旧 → 总空闲也要够。
    const size_t peak = (want + v.capacity()) * sizeof(Pdf::Impl::XrefEnt) + kXrefHeapGuard;
    if (largestFreeBlock() < want * sizeof(Pdf::Impl::XrefEnt) + kXrefHeapGuard ||
        totalFreeHeap() < peak) {
      // 退一步: 小步增长, 能多放几条是几条(而不是整张表作废)。
      want = v.size() + 256;
      const size_t peak2 = (want + v.capacity()) * sizeof(Pdf::Impl::XrefEnt) + kXrefHeapGuard;
      if (want > kMaxXrefEntries || largestFreeBlock() < want * sizeof(Pdf::Impl::XrefEnt) + kXrefHeapGuard ||
          totalFreeHeap() < peak2) {
        // 同一本书只提示一次, 否则堆紧张时会把这条日志刷几百行(实测 M.pdf 一次性打了 400+ 行)。
        if (!impl->xrefLimitLogged_) {
          LOG_INF(kTag, "xref limit reached (%u entries, heap tight)", (unsigned)v.size());
          impl->xrefLimitLogged_ = true;
        }
        return false;
      }
    }
    v.reserve(want);
    if (v.capacity() < want) {
      return false;
    }
  }
  v.push_back(e);
  return true;
}

// 【作用】写"普通文件对象"条目(偏移越界或堆不足时静默丢弃)。
// 【入参】num —— 对象号; off —— 文件绝对偏移。【返回值】bool —— true=写入。
bool pushXrefFile(Pdf::Impl* impl, uint32_t num, uint32_t off) {
  if (!Pdf::Impl::XrefEnt::encodableFile(off)) {
    return false;
  }
  return pushXref(impl, Pdf::Impl::XrefEnt::makeFile(num, off));
}

// 【作用】写"对象流内对象"条目。
// 【入参】num —— 对象号; objStm —— 对象流对象号; idx —— 流内下标。【返回值】bool —— true=写入。
bool pushXrefStream(Pdf::Impl* impl, uint32_t num, uint32_t objStm, uint32_t idx) {
  if (!Pdf::Impl::XrefEnt::encodableStream(objStm, idx)) {
    return false;
  }
  return pushXref(impl, Pdf::Impl::XrefEnt::makeStream(num, objStm, static_cast<uint16_t>(idx)));
}

// 【作用】绕过堆闸门的"强制单条插入": 仅在 vector 当前容量还有余量(无需重新分配)时插入成功,
//   用于 xref 被堆上限截断后, 仍能缓存按需定位到的关键对象(目录/页面), 避免重复全文件扫描。
//   【入参】impl —— 解析状态; e —— 待写条目。【返回值】bool —— true=已插入缓存(失败则交给调用方直接解析, 不冒险扩容)。
bool pushXrefForce(Pdf::Impl* impl, const Pdf::Impl::XrefEnt& e) {
  auto& v = impl->xref;
  if (v.size() < v.capacity()) {
    v.push_back(e);  // 现有容量足够 → push_back 不触发重新分配, 安全(不会走到抛异常 → abort 的路径)
    return true;
  }
  return false;  // 容量已满且堆紧张: 不调用 reserve(可能抛异常 → abort), 交由调用方直接解析
}

// xref【一次性预留】专用的堆守卫(比常规扩容的 kXrefHeapGuard 小得多):
//   预留发生在 open 早期 —— xref 解析阶段还没有对象流缓冲(64KB 那个是 renderPage 入口才分配),
//   帧缓冲此时也已推完屏。若沿用 24KB 守卫, 1740 条(14KB) 就要求 38KB 连续块, 而实测打开
//   大 PDF 时 largest 只有 ~34KB —— 就差这一口气, 于是退化成翻倍扩容(峰值 48KB)直接失败,
//   xref 被截断在 1280 条 → 高编号对象(目录 1740)进不了表 → 触发全文件扫描。
constexpr size_t kXrefReserveGuard = 8 * 1024;

// 【作用】按【预估对象总数】一次性给 xref 开好容量, 消除后续 std::vector 翻倍扩容的峰值需求。
//   【为什么这是关键】vector 扩容瞬间【新旧两块并存】: 1024→2048 时峰值 = (2048+1024)*8 = 24KB,
//   再加 kXrefHeapGuard(24KB) 就是 48KB —— 无 PSRAM 的 300KB DRAM 上常常掏不出来, 于是闸门
//   拒绝扩容、xref 被截断, 高编号对象进不了表, 上层只能全文件扫描兜底(慢且易顶穿 TWDT)。
//   而 reserve() 是【单次】连续分配: 只要 largest >= n*字节 + 守卫即可, 不存在翻倍峰值。
//   【为什么要在 push 之前调用】容量为空时 reserve 只需 n*8; 表里已有 1024 条时还要额外
//   扛住旧块的 8KB(峰值 = 新 + 旧), 能开到的条数变少 —— 故调用点越早越好。
// 【入参】impl —— 解析状态; want —— 预估对象数(trailer 的 /Size, 或经典表 subsection 的 start+count)。
// 【返回值】bool —— true=容量已达目标(或已按堆可承受上限开到最大); false=堆太紧, 一条都开不出来。
bool reserveXref(Pdf::Impl* impl, size_t want) {
  auto& v = impl->xref;
  if (want <= v.capacity()) {
    return true;  // 已够: 幂等, 重复调用无副作用
  }
  if (want > kMaxXrefEntries) {
    want = kMaxXrefEntries;
  }
  constexpr size_t unit = sizeof(Pdf::Impl::XrefEnt);
  const size_t largest = largestFreeBlock();
  // 已有容量时 reserve 要【先分配新块、拷完才释放旧块】→ 峰值 = 新 + 旧, 预算须扣掉旧块。
  const size_t oldBytes = v.capacity() * unit;
  const size_t guard = kXrefReserveGuard + oldBytes;
  const size_t availBytes = (largest > guard) ? (largest - guard) : 0;
  size_t n = availBytes / unit;
  if (n > want) {
    n = want;
  }
  if (n <= v.capacity()) {
    return false;  // 堆太紧: 连多开一条都做不到, 保持现状(交给 pushXref 的常规闸门)
  }
  // 已确保 largest >= n*unit + 守卫 → 单次连续分配, -fno-exceptions 下不会走到
  //   "operator new 失败 → __cxa_throw → std::terminate → abort()" 的整机重启路径。
  v.reserve(n);
  return v.capacity() >= n;
}

// 【作用】xref 找不到某对象时的兜底定位: 全文件扫 "num 0 obj" 拿绝对偏移。
//   用于堆紧张导致 xref 截断、高编号对象(如目录 1740)未收录的场景, 保证关键对象仍可解析, 且不依赖堆闸门。
//   [2026-09-14 卡死防御] 带累计字节预算(kMaxLocateScanBytes): xref 被截断的文档里走页树会产生
//   几十次本调用(每个 miss 一次全文件扫描), 21MB 文件累计数百 MB SD 读 → loopTask 冻结数十分钟
//   (看门狗被周期喂狗, 不会复位)。预算用尽后返回 false, 让 load 以明确错误快速失败。
// 【入参】impl/f —— 解析状态与文件; num —— 目标对象号; outOff —— 出参绝对偏移。
// 【返回值】bool —— true=定位到(取文件内最后一个匹配, 增量更新里最后一个才是最新版本);
//                   false=未找到 / 预算用尽(只打一次日志)。
constexpr uint64_t kMaxLocateScanBytes = 256ull * 1024 * 1024;  // 累计扫描 256MB 封顶(小文件可扫很多次)
bool locateObjByScan(Pdf::Impl* impl, HalFile& f, uint32_t num, uint32_t& outOff) {
  if (impl->locateScanBytes_ > kMaxLocateScanBytes) {
    // 只打一次: 用"超出预算再进这里"的幂等日志(重复调用会刷屏, 同 xrefLimitLogged_ 思路)
    static bool s_budgetLogged = false;
    if (!s_budgetLogged) {
      LOG_ERR(kTag, "locate scan budget exhausted (%llu KB scanned), giving up (PDF too large for memory)",
              static_cast<unsigned long long>(impl->locateScanBytes_ / 1024));
      s_budgetLogged = true;
    }
    return false;
  }
  impl->locateScanBytes_ += f.size();  // 本次将全文件扫描一遍, 先记账(与 rebuildByScan 的 feedWatchdog 同节奏)
  const size_t fs = f.size();
  if (fs == 0) {
    return false;
  }
  // 每次进入都留一条可诊断日志: "卡死只有 2 行 log"的排查痛点就是看不到这条链路在反复全文件扫描。
  LOG_INF(kTag, "locate obj %u by full scan (%u KB, total scanned %llu KB)",
          (unsigned)num, static_cast<unsigned>(fs / 1024),
          static_cast<unsigned long long>(impl->locateScanBytes_ / 1024));
  constexpr size_t kChunk = 4096;
  std::string carry;
  std::string block;
  uint32_t hit = 0;
  bool found = false;
  char pat[32];
  const int plen = snprintf(pat, sizeof(pat), "%u 0 obj", (unsigned)num);
  if (plen <= 0) {
    return false;
  }
  for (size_t off = 0; off < fs; off += kChunk) {
    // 每 32 块(128KB)喂一次看门狗(理由同 rebuildByScan): 本函数同样全文件扫描,
    // 且常与 rebuildByScan 连续调用, 累计耗时更容易顶穿 TWDT 的 5s。
    if (((off / kChunk) & 31u) == 0) {
      feedWatchdog();
    }
    size_t want = fs - off;
    if (want > kChunk) {
      want = kChunk;
    }
    block.resize(want);
    if (!f.seek(off)) {
      break;
    }
    const int got = f.read(&block[0], want);
    if (got <= 0) {
      break;
    }
    block.resize(static_cast<size_t>(got));
    const std::string s = carry + block;
    size_t p = 0;
    for (;;) {
      const size_t q = s.find(pat, p);
      if (q == std::string::npos) {
        break;
      }
      // 前缀必须是非数字分隔符, 避免 "11740 0 obj" 之类误命中(同一行不得是更长的数字后缀)。
      if (q == 0 || !(s[q - 1] >= '0' && s[q - 1] <= '9')) {
        const int64_t absOff = static_cast<int64_t>(off) - static_cast<int64_t>(carry.size()) +
                               static_cast<int64_t>(q);
        if (absOff >= 0) {
          hit = static_cast<uint32_t>(absOff);
          found = true;
        }
      }
      p = q + static_cast<size_t>(plen);
    }
    carry = s.substr(s.size() > 32 ? s.size() - 32 : 0);
  }
  if (found) {
    outOff = hit;
  }
  return found;
}

// 【作用】在 Impl 上解析"位于 offset 处"的间接对象(形如 "12 0 obj ... endobj")。
//   【关键】流对象只解析字典, 数据区只记录 (偏移, 长度), 不读进内存。
// 【入参】impl —— 解析状态; f —— 已打开文件; offset —— 对象起始绝对偏移; out —— 出参对象。
// 【返回值】bool —— true=解析成功。
bool parseIndirectObject(Pdf::Impl* impl, HalFile& f, int64_t offset, Obj& out);

// 【作用】解析对象流(ObjStm)并把其中第 idx 个对象取出。
// 【入参】impl —— 解析状态; f —— 已打开文件; objStmNum —— 对象流的对象号; idx —— 流内下标;
//        out —— 出参对象。
// 【返回值】bool —— true=取到。
bool loadFromObjStm(Pdf::Impl* impl, HalFile& f, uint32_t objStmNum, uint32_t idx, Obj& out);
// 【作用】从 SD 预解压临时文件里取对象流内对象(整个对象流已解压成裸字节躺在 SD 上)。
// 【入参】impl/f —— 解析状态与文件(读对象流字典用); tempPath —— 临时文件路径;
//         objStmNum/idx —— 对象流号与流内下标; out —— 出参对象。
// 【返回值】bool —— true=取到并解析成功。
bool loadFromObjStmTemp(Pdf::Impl* impl, HalFile& f, const std::string& tempPath, uint32_t objStmNum,
                        uint32_t idx, Obj& out);

// =====================================================================
// 6. 对象解析(惰性: 只在需要时解析某个对象号, 不建整份对象树)
// =====================================================================

// 递归深度上限: 防御恶意/损坏文档的深层嵌套把栈打爆(本项目要求函数局部变量 <256B,
//   深度 32 层 × 每层一个 Obj(约 80B)约 2.5KB, 在安全范围内)。
constexpr int kMaxDepth = 32;

// 【作用】解析一个 PDF 值(数字/名字/串/数组/字典/流/引用/关键字)。
// 【入参】impl —— 解析状态(用于解析 /Length 这类可能是间接引用的值);
//        f —— 已打开文件; tk —— Token 流; out —— 出参对象; depth —— 当前递归深度;
//        srcStart —— 当前 Source 在文件中的起点(用于算 stream 数据区绝对偏移)。
// 【返回值】bool —— true=解析成功。
bool parseValue(Pdf::Impl* impl, HalFile& f, Tokenizer& tk, Obj& out, int depth, int64_t srcStart);

// [2026-09-09] parseDictBody 已内联进 parseValue 的 DictOpen 分支(见其定义), 此函数删除。
//   目的: 消除"parseValue→parseDictBody→parseValue"互递归每层多一帧的 C 栈开销,
//   深嵌套 PDF 不再打穿 12288 字节渲染栈。语义与内联前完全一致。

bool parseValue(Pdf::Impl* impl, HalFile& f, Tokenizer& tk, Obj& out, int depth, int64_t srcStart) {
  if (depth > kMaxDepth) {
    return false;  // 嵌套过深: 防御性放弃(见 kMaxDepth 注释)
  }
  // 栈保护改由上方 depth 守卫(kMaxDepth=32)承担; 不再用 freeStackBytes() 字节守卫——
  //   它读的是 FreeRTOS 历史最小剩余栈(uxTaskGetStackHighWaterMark, 只降不升), 深页渲染后会永久卡低位,
  //   导致之后每一次递归入口都误判"栈不足"而 return false(正是"首张深页后所有页 page object missing"的根因)。
  Tok k;
  std::string t;
  if (!tk.next(k, t)) {
    return false;
  }
  switch (k) {
    case Tok::Name:
      out.type = ObjType::Name;
      out.str = t;
      return true;
    case Tok::Str:
      out.type = ObjType::Str;
      out.str = t;
      return true;
    case Tok::DictOpen: {
      // [2026-09-09] 原 parseDictBody 已内联至此, 消除"parseValue→parseDictBody→parseValue"
      //   互递归每层多一帧的栈开销, 深嵌套 PDF 不再打穿 12288 字节渲染栈(见崩溃复盘)。
      out.type = ObjType::Dict;
      for (;;) {
        Tok k;
        std::string t;
        if (!tk.next(k, t)) {
          return false;
        }
        if (k == Tok::DictClose) {
          break;
        }
        if (k != Tok::Name) {
          continue;  // 非法键: 跳过该 Token 继续, 尽量把字典救回来
        }
        Obj v;
        if (!parseValue(impl, f, tk, v, depth + 1, srcStart)) {
          return false;
        }
        out.dict.emplace_back(t, std::move(v));
      }

      // 字典后面是否紧跟 stream? 是则该对象是流。
      Tok k;
      std::string t;
      if (!tk.next(k, t)) {
        return true;  // EOF 紧随字典: 就是普通字典
      }
      if (k == Tok::Keyword && t == "stream") {
        // stream 关键字后必须跳过单个 EOL(\r\n 或 \n 或 \r), 之后才是数据。
        out.type = ObjType::Stream;
        out.streamOff = srcStart + tk.tell();
        {
          FileRangeSource probe(&f, out.streamOff, 2);
          uint8_t two[2] = {0, 0};
          const int got = probe.read(two, 2);
          int skip = 0;
          if (got >= 1 && two[0] == 0x0D) {
            skip = 1;
            if (got >= 2 && two[1] == 0x0A) {
              skip = 2;
            }
          } else if (got >= 1 && two[0] == 0x0A) {
            skip = 1;
          }
          out.streamOff += skip;
        }
      } else {
        tk.pushBack(k, t);
      }
      return true;
    }
    case Tok::ArrOpen: {
      out.type = ObjType::Array;
      for (;;) {
        Tok ak;
        std::string at;
        if (!tk.next(ak, at)) {
          return false;
        }
        if (ak == Tok::ArrClose) {
          return true;
        }
        tk.pushBack(ak, at);
        Obj v;
        if (!parseValue(impl, f, tk, v, depth + 1, srcStart)) {
          return false;
        }
        out.arr.push_back(std::move(v));
      }
    }
    case Tok::Keyword:
      if (t == "true") {
        out.type = ObjType::Bool;
        out.b = true;
        return true;
      }
      if (t == "false") {
        out.type = ObjType::Bool;
        out.b = false;
        return true;
      }
      if (t == "null") {
        out.type = ObjType::Null;
        return true;
      }
      return false;  // 其它关键字(obj/endobj/R 等)不应出现在这个位置
    case Tok::Number: {
      // 先按数字解析, 再看是否其实是间接引用 "N G R"。
      const bool isInt = t.find('.') == std::string::npos;
      Obj num;
      num.type = isInt ? ObjType::Int : ObjType::Real;
      num.num = strtod(t.c_str(), nullptr);

      Tok k2;
      std::string t2;
      if (!tk.next(k2, t2)) {
        out = num;
        return true;
      }
      if (k2 == Tok::Number) {
        Tok k3;
        std::string t3;
        if (tk.next(k3, t3) && k3 == Tok::Keyword && t3 == "R") {
          out.type = ObjType::Ref;
          out.refNum = static_cast<uint32_t>(strtol(t.c_str(), nullptr, 10));
          out.refGen = static_cast<uint16_t>(strtol(t2.c_str(), nullptr, 10));
          return true;
        }
        tk.pushBack(k3, t3);
      }
      tk.pushBack(k2, t2);
      out = num;
      return true;
    }
    default:
      return false;
  }
}

// 【作用】解析"位于 offset 处"的间接对象 "N G obj <value> endobj"。
// 【入参】impl —— 解析状态; f —— 已打开文件; offset —— 对象起始绝对偏移; out —— 出参对象。
// 【返回值】bool —— true=解析成功。
bool parseIndirectObject(Pdf::Impl* impl, HalFile& f, int64_t offset, Obj& out) {
  (void)impl;
  const size_t fileSize = f.size();
  if (offset < 0 || static_cast<size_t>(offset) >= fileSize) {
    return false;
  }
  // 栈保护改由 parseValue 的 depth 守卫(kMaxDepth=32)承担; 不再用 freeStackBytes() 字节守卫(见 parseValue 上方注释)。
  const uint32_t len = static_cast<uint32_t>(fileSize - static_cast<size_t>(offset));
  FileRangeSource src(&f, offset, len);
  Lexer lx(&src);
  Tokenizer tk(lx);

  Tok k;
  std::string t;
  // 吞掉 "N G obj" 三个 Token。
  for (int i = 0; i < 3; ++i) {
    if (!tk.next(k, t)) {
      return false;
    }
  }
  Obj v;
  if (!parseValue(impl, f, tk, v, 0, offset)) {
    return false;
  }

  // 流对象的 /Length 可能是间接引用, 需要解析出来才是真实长度。
  if (v.type == ObjType::Stream) {
    const Obj* lengthObj = v.find("Length");
    if (lengthObj != nullptr && lengthObj->type == ObjType::Ref) {
      Obj resolved;
      if (impl != nullptr) {
        // 作用: 递归解析 /Length 指向的整数对象(在 xref 建好之后才可用)。
        //   这里用一个"最小解析": 直接读该对象号的数值部分, 避免与 resolve 形成循环依赖。
        const size_t fs = f.size();
        if (impl->xref.empty() == false) {
          const auto* e = impl->findXref(lengthObj->refNum);
          if (e != nullptr && !e->inStream() && static_cast<size_t>(e->off()) < fs) {
            FileRangeSource s2(&f, static_cast<int64_t>(e->off()),
                               static_cast<uint32_t>(fs - static_cast<size_t>(e->off())));
            Lexer lx2(&s2);
            Tokenizer tk2(lx2);
            Tok kk;
            std::string tt;
            for (int i = 0; i < 3; ++i) {
              if (!tk2.next(kk, tt)) {
                break;
              }
            }
            if (kk == Tok::Number) {
              v.streamLen = static_cast<uint32_t>(strtol(tt.c_str(), nullptr, 10));
            }
          }
        }
      }
    } else if (lengthObj != nullptr) {
      v.streamLen = static_cast<uint32_t>(asNum(*lengthObj, 0));
    }
  }
  out = std::move(v);
  return true;
}

// 【作用】解析对象流(ObjStm)并把其中第 idx 个对象取出。
//   对象流结构: 解压后是 "objNum1 off1 objNum2 off2 ... (共 /N 对)" 头部 + N 个对象体,
//   第 i 个对象的字节范围是 [off_i, 下一个 off) —— 本项目只取其中一个, 故取到末尾即可。
// 【入参】impl —— 解析状态; f —— 已打开文件; objStmNum —— 对象流对象号; idx —— 流内下标(0 起);
//        out —— 出参对象。
// 【返回值】bool —— true=取到。
bool loadFromObjStm(Pdf::Impl* impl, HalFile& f, uint32_t objStmNum, uint32_t idx, Obj& out) {
  // 预解压实阶段在走对象图: 记下这个对象流, 供导出成 SD 临时文件(去重)。
  if (g_recordObjStms) {
    bool seen = false;
    for (const uint32_t v : impl->touchedObjStms) {
      if (v == objStmNum) {
        seen = true;
        break;
      }
    }
    if (!seen) {
      impl->touchedObjStms.push_back(objStmNum);
    }
  }
  // SD 预解压模式优先: 帧缓冲借用阶段已把整个对象流解到 SD, 直接从文件切片,
  //   不受堆缓冲 largest-16KB 上限约束(碎片堆下大对象流的关键路径)。
  //   ⚠️ 必须排在堆缓存之前 —— 堆缓存里可能躺着【被截断】的同号对象流。
  if (g_objStmTemps != nullptr) {
    for (const auto& kv : *g_objStmTemps) {
      if (kv.first == objStmNum) {
        return loadFromObjStmTemp(impl, f, kv.second, objStmNum, idx, out);
      }
    }
  }
  if (impl->objStmNum != objStmNum) {
    Obj stm;
    // 作用: findXref(objStmNum) —— 对象流本身一定是个普通对象(type 1), 先按 xref 定位它。
    const auto* e = impl->findXref(objStmNum);
    if (e == nullptr || e->inStream()) {
      LOG_DBG(kTag, "objstm %u: xref entry missing (type=%d)", (unsigned)objStmNum,
              e ? (e->inStream() ? 2 : 1) : -1);
      return false;
    }
    if (!parseIndirectObject(impl, f, static_cast<int64_t>(e->off()), stm) || stm.type != ObjType::Stream) {
      LOG_DBG(kTag, "objstm %u: not a stream at offset %u", (unsigned)objStmNum, (unsigned)e->off());
      return false;
    }
    const Obj* n = stm.find("N");
    const Obj* first = stm.find("First");
    if (n == nullptr || first == nullptr) {
      LOG_DBG(kTag, "objstm %u: /N or /First missing", (unsigned)objStmNum);
      return false;
    }
    const uint32_t count = static_cast<uint32_t>(asNum(*n, 0));
    const uint32_t firstOff = static_cast<uint32_t>(asNum(*first, 0));
    if (count == 0 || count > 4096) {
      LOG_DBG(kTag, "objstm %u: bad /N=%u", (unsigned)objStmNum, (unsigned)count);
      return false;  // 异常大: 放弃(防御内存被打爆)
    }

    // 把流数据(经 Flate 解压)读进【一次性定长】堆缓冲。
    //   ⚠️ 不能像原来那样往 std::string 里 append: string 按 2 倍扩容, 扩到 64KB 时要 128KB
    //   连续块, 在没有 PSRAM 的机器上必然 bad_alloc → abort。这里改成"按剩余堆算上限 →
    //   nothrow 一次分配 → 填满为止": 全程不再扩容, 分不到就优雅放弃。
    //   上限 64KB(对象流里塞 200 个对象通常只要十几 KB), 且必须给别处留 16KB 余量。
    size_t cap = 64 * 1024;
    {
      const size_t largest = largestFreeBlock();
      if (largest < cap + 16384) {
        cap = (largest > 20480) ? (largest - 16384) : 0;
      }
    }
    if (cap < 4096) {
      LOG_DBG(kTag, "objstm %u: heap too tight for stream buffer", (unsigned)objStmNum);
      return false;
    }
    auto buf = makeUniqueNoThrow<uint8_t[]>(cap);
    if (!buf) {
      LOG_DBG(kTag, "objstm %u: no memory for stream buffer (%u B)", (unsigned)objStmNum, (unsigned)cap);
      return false;
    }
    size_t used = 0;
    {
      FileRangeSource raw(&f, stm.streamOff, stm.streamLen);
      FlateSource fl(&f, stm.streamOff, stm.streamLen);
      bool useFlate = false;
      const Obj* filter = stm.find("Filter");
      if (filter != nullptr) {
        if (filter->type == ObjType::Name && filter->str == "FlateDecode") {
          useFlate = true;
        } else if (filter->type == ObjType::Array && !filter->arr.empty() && filter->arr[0].type == ObjType::Name &&
                   filter->arr[0].str == "FlateDecode") {
          useFlate = true;
        }
      }
      Source* s = useFlate ? static_cast<Source*>(&fl) : static_cast<Source*>(&raw);
      if (useFlate && !fl.init()) {
        LOG_DBG(kTag, "objstm %u: inflate init failed", (unsigned)objStmNum);
        return false;
      }
      uint8_t chunk[512];
      for (;;) {
        const int got = s->read(chunk, static_cast<int>(sizeof(chunk)));
        if (got <= 0) {
          break;
        }
        if (used + static_cast<size_t>(got) > cap) {
          break;  // 超过上限: 截断(后面的对象取不到, 但不会崩)
        }
        memcpy(buf.get() + used, chunk, static_cast<size_t>(got));
        used += static_cast<size_t>(got);
      }
    }
    if (used <= firstOff) {
      LOG_DBG(kTag, "objstm %u: data %u bytes <= /First %u", (unsigned)objStmNum, (unsigned)used,
              (unsigned)firstOff);
      return false;
    }

    // 解析头部: count 对 "objNum offset"。
    //   只保留 offset 表(objStmOffs): 对象号在取对象时由 xref 直接给出, 存下来纯属浪费内存。
    impl->objStmOffs.clear();
    if (largestFreeBlock() < count * sizeof(uint32_t) + 8192) {
      LOG_DBG(kTag, "objstm %u: heap too tight for /N=%u offsets", (unsigned)objStmNum, (unsigned)count);
      return false;
    }
    impl->objStmOffs.reserve(count);
    {
      const char* p = reinterpret_cast<const char*>(buf.get());
      size_t pos = 0;
      for (uint32_t i = 0; i < count; ++i) {
        while (pos < used && (p[pos] < '0' || p[pos] > '9')) {
          ++pos;
        }
        if (pos >= used) {
          break;
        }
        while (pos < used && p[pos] >= '0' && p[pos] <= '9') {
          ++pos;
        }
        while (pos < used && (p[pos] < '0' || p[pos] > '9')) {
          ++pos;
        }
        if (pos >= used) {
          break;
        }
        // 手写定界解析(不用 strtoul): 缓冲不是 NUL 结尾的, strtoul 可能一路读到缓冲外。
        uint32_t b = 0;
        while (pos < used && p[pos] >= '0' && p[pos] <= '9') {
          b = b * 10u + static_cast<uint32_t>(p[pos] - '0');
          ++pos;
        }
        impl->objStmOffs.push_back(b);
      }
    }
    // 判定 offset 基准: 若首个 offset 小于 /First, 说明它相对对象数据区(野写法), 取值要加 /First。
    impl->objStmBase = (!impl->objStmOffs.empty() && impl->objStmOffs[0] < firstOff) ? firstOff : 0;
    impl->objStmNum = objStmNum;
    impl->objStmBuf = std::move(buf);
    impl->objStmBufLen = used;
  }

  if (idx >= impl->objStmOffs.size()) {
    LOG_DBG(kTag, "objstm %u: idx %u >= %u objects", (unsigned)objStmNum, (unsigned)idx,
            (unsigned)impl->objStmOffs.size());
    return false;
  }
  // 头部里的 offset 是相对 objStmBase(见 Impl::objStmBase 注释), 两两相减取区间即可。
  const size_t base = impl->objStmBase;
  const size_t start = base + impl->objStmOffs[idx];
  const size_t end = (idx + 1 < impl->objStmOffs.size()) ? (base + impl->objStmOffs[idx + 1])
                                                         : impl->objStmBufLen;
  if (start >= end || end > impl->objStmBufLen) {
    LOG_DBG(kTag, "objstm %u: bad slice start=%u end=%u data=%u", (unsigned)objStmNum, (unsigned)start,
            (unsigned)end, (unsigned)impl->objStmBufLen);
    return false;
  }
  // 用内存源解析该对象体(它不是 "N G obj" 形式, 直接解析值即可)。
  //   ⚠️ 零拷贝: 直接指进 objStmBuf, 不 substr 出 std::string —— 每个对象都拷一份的话,
  //   一本几百页的书会触发几百次堆分配, 在碎片堆上迟早 bad_alloc → abort。
  struct MemSource : public Source {
    const uint8_t* s = nullptr;
    size_t n = 0;
    size_t p = 0;
    int read(uint8_t* dst, int maxLen) override {
      if (p >= n) {
        return 0;
      }
      int k = static_cast<int>(n - p);
      if (k > maxLen) {
        k = maxLen;
      }
      memcpy(dst, s + p, static_cast<size_t>(k));
      p += static_cast<size_t>(k);
      return k;
    }
  } ms;
  ms.s = impl->objStmBuf.get() + start;
  ms.n = end - start;
  Lexer lx(&ms);
  Tokenizer tk(lx);
  const bool pv = parseValue(impl, f, tk, out, 0, 0);
  if (!pv) {
    LOG_DBG(kTag, "objstm %u: parseValue failed, body='%.*s'", (unsigned)objStmNum,
            ms.n > 80 ? 80 : (int)ms.n, reinterpret_cast<const char*>(ms.s));
  } else {
    LOG_DBG(kTag, "objstm %u: got type=%d", (unsigned)objStmNum, (int)out.type);
  }
  return pv;
}

// 【作用】从 SD 预解压临时文件里取对象流内对象: 头部(前 /First 字节)在临时文件开头,
//         对象体按头部 offset 表切片(与堆模式同一套解析, 只是数据在 SD 不在堆)。
// 【入参】impl/f —— 解析状态与文件(读对象流对象字典, 拿 /N /First); tempPath ——
//         临时文件路径; objStmNum/idx —— 对象流号与流内下标; out —— 出参对象。
// 【返回值】bool —— true=取到并解析成功。
bool loadFromObjStmTemp(Pdf::Impl* impl, HalFile& f, const std::string& tempPath, uint32_t objStmNum,
                        uint32_t idx, Obj& out) {
  // 对象流对象本体一定是普通对象(type 1), 按 xref 定位并解析其字典。
  const auto* e = impl->findXref(objStmNum);
  if (e == nullptr || e->inStream()) {
    return false;
  }
  Obj stm;
  if (!parseIndirectObject(impl, f, static_cast<int64_t>(e->off()), stm) || stm.type != ObjType::Stream) {
    return false;
  }
  const Obj* n = stm.find("N");
  const Obj* first = stm.find("First");
  if (n == nullptr || first == nullptr) {
    return false;
  }
  const uint32_t count = static_cast<uint32_t>(asNum(*n, 0));
  const uint32_t firstOff = static_cast<uint32_t>(asNum(*first, 0));
  if (count == 0 || count > 4096 || idx >= count || firstOff == 0 || firstOff > 8192) {
    return false;  // 头部(≤/First 字节)异常大: 防御
  }
  HalFile tf;
  if (!Storage.openFileForRead(kTag, tempPath, tf)) {
    LOG_DBG(kTag, "objstm %u: temp open failed: %s", (unsigned)objStmNum, tempPath.c_str());
    return false;
  }
  const size_t total = tf.size();
  if (total <= firstOff) {
    return false;
  }
  // 头部读进小缓冲(≤ /First ≤ 8KB, nothrow)。
  auto head = makeUniqueNoThrow<uint8_t[]>(firstOff);
  if (head == nullptr) {
    return false;
  }
  if (!tf.seek(0) || tf.read(head.get(), firstOff) != static_cast<int>(firstOff)) {
    return false;
  }
  // 解析 count 对 offset(与堆模式同款定界手法)。reserve 走会抛异常的 operator new,
  // 必须先用最大连续块兜底(与堆模式同款闸门)。
  if (largestFreeBlock() < count * sizeof(uint32_t) + 8192) {
    LOG_DBG(kTag, "objstm %u(temp): heap too tight for /N=%u offsets", (unsigned)objStmNum,
            (unsigned)count);
    return false;
  }
  std::vector<uint32_t> offs;
  offs.reserve(count);
  {
    const char* p = reinterpret_cast<const char*>(head.get());
    size_t pos = 0;
    for (uint32_t i = 0; i < count; ++i) {
      while (pos < firstOff && (p[pos] < '0' || p[pos] > '9')) {
        ++pos;
      }
      if (pos >= firstOff) {
        break;
      }
      while (pos < firstOff && p[pos] >= '0' && p[pos] <= '9') {
        ++pos;  // 跳过对象号(对象号由调用方给出, 不需要存)
      }
      while (pos < firstOff && (p[pos] < '0' || p[pos] > '9')) {
        ++pos;
      }
      if (pos >= firstOff) {
        break;
      }
      uint32_t b = 0;
      while (pos < firstOff && p[pos] >= '0' && p[pos] <= '9') {
        b = b * 10u + static_cast<uint32_t>(p[pos] - '0');
        ++pos;
      }
      offs.push_back(b);
    }
  }
  if (idx >= offs.size()) {
    return false;
  }
  // 判定 offset 基准(与堆模式同款): 首个 offset < /First → 相对对象数据区, 要 +/First。
  const size_t base = (!offs.empty() && offs[0] < firstOff) ? firstOff : 0;
  const size_t start = base + offs[idx];
  const size_t end = (idx + 1 < offs.size()) ? (base + offs[idx + 1]) : total;
  if (start >= end || end > total) {
    LOG_DBG(kTag, "objstm %u(temp): bad slice start=%u end=%u total=%u", (unsigned)objStmNum,
            (unsigned)start, (unsigned)end, (unsigned)total);
    return false;
  }
  const size_t len = end - start;
  if (len > 16384) {
    return false;  // 单个对象 > 16KB: 异常, 放弃
  }
  auto body = makeUniqueNoThrow<uint8_t[]>(len);
  if (body == nullptr) {
    return false;
  }
  if (!tf.seek(start) || tf.read(body.get(), len) != static_cast<int>(len)) {
    return false;
  }
  struct MemSource : public Source {
    const uint8_t* s = nullptr;
    size_t n = 0;
    size_t p = 0;
    int read(uint8_t* dst, int maxLen) override {
      if (p >= n) {
        return 0;
      }
      int k = static_cast<int>(n - p);
      if (k > maxLen) {
        k = maxLen;
      }
      memcpy(dst, s + p, static_cast<size_t>(k));
      p += static_cast<size_t>(k);
      return k;
    }
  } ms;
  ms.s = body.get();
  ms.n = len;
  Lexer lx(&ms);
  Tokenizer tk(lx);
  return parseValue(impl, f, tk, out, 0, 0);
}

}  // namespace

namespace {

// 【作用】按对象号取对象(自动解间接引用; 支持普通对象与对象流内对象两种存放方式)。
// 【入参】impl —— 解析状态; f —— 已打开文件; num —— 对象号; out —— 出参。
// 【返回值】bool —— true=取到。
bool getObjByNum(Pdf::Impl* impl, HalFile& f, uint32_t num, Obj& out) {
  // [2026-09-09] 注意: 此函数顶层入口【不】加 freeStackBytes() 字节守卫。
  //   原因: freeStackBytes() 返回的是"本任务启动以来的历史最小剩余栈"(uxTaskGetStackHighWaterMark,
  //   只降不升)。一旦某次深页渲染把历史最小值压到阈值以下, 该值会【永久】停留低位,
  //   导致之后【每一次】顶层 getObjByNum(含 renderPage 取页字典)都误判栈不足而 return false ——
  //   实测表现为: 首张重页渲染后, 所有页(含重试)一律 page object missing。
  //   故全局已移除 freeStackBytes() 字节守卫, 递归保护统一改由 deref / parseIndirectObject / walkPageTree /
  //   parseValue 各自的 depth 守卫(kMaxDepth=32 / deref depth>8 / walkPageTree depth>32)承担——这些守卫是
  //   per-call 的、每次调用自然归零, 不会因历史低水位误伤顶层调用。
  const auto* e = impl->findXref(num);
  if (e == nullptr) {
    // xref 可能因堆紧张被截断(高编号对象未收录)。兜底: 全文件扫 "num 0 obj" 定位该对象,
    // 不依赖堆闸门, 保证目录/页面等关键对象在内存受限时仍可取(见 locateObjByScan)。
    uint32_t off = 0;
    if (locateObjByScan(impl, f, num, off)) {
      pushXrefForce(impl, Pdf::Impl::XrefEnt::makeFile(num, off));  // 尽力缓存, 失败无妨
      return parseIndirectObject(impl, f, static_cast<int64_t>(off), out);
    }
    LOG_DBG(kTag, "getObjByNum(%u): no xref entry", (unsigned)num);
    return false;
  }
  if (!e->inStream()) {
    return parseIndirectObject(impl, f, static_cast<int64_t>(e->off()), out);
  }
  return loadFromObjStm(impl, f, e->objStm(), e->idx(), out);
  return false;
}

// 【作用】解引用: 非 Ref 原样返回; Ref 则解析出目标对象(最多追 8 层, 防御引用环)。
// 【入参】impl —— 解析状态; f —— 已打开文件; in —— 输入对象; out —— 出参; depth —— 当前层。
// 【返回值】bool —— true=取到。
bool deref(Pdf::Impl* impl, HalFile& f, const Obj& in, Obj& out, int depth) {
  if (in.type != ObjType::Ref) {
    out = in;
    return true;
  }
  // 栈保护改由下方 depth>8 守卫承担; 不再用 freeStackBytes() 字节守卫(见 parseValue 上方注释)。
  if (depth > 8) {
    return false;
  }
  Obj tmp;
  if (!getObjByNum(impl, f, in.refNum, tmp)) {
    return false;
  }
  return deref(impl, f, tmp, out, depth + 1);
}

// 【作用】取字典里某个键, 并自动解引用(页面/资源/字体等字典的值常常是间接引用)。
// 【入参】impl/f —— 同上; dict —— 源字典; key —— 键名; out —— 出参。
// 【返回值】bool —— true=取到。
bool dictGet(Pdf::Impl* impl, HalFile& f, const Obj& dict, const char* key, Obj& out) {
  const Obj* v = dict.find(key);
  if (v == nullptr) {
    return false;
  }
  return deref(impl, f, *v, out, 0);
}

// 【作用】取字典里某个键对应的数字(不存在或非数字时返回默认值)。
// 【入参】def —— 取不到时的返回值。【返回值】double —— 数值。
double dictNum(Pdf::Impl* impl, HalFile& f, const Obj& dict, const char* key, double def) {
  Obj v;
  if (!dictGet(impl, f, dict, key, v)) {
    return def;
  }
  return asNum(v, def);
}

// =====================================================================
// 7. 交叉引用表(xref): 经典表 与 xref 流(PDF 1.5+)两条路径
// =====================================================================

// 【作用】解析经典 xref 表("xref\n0 5\n0000000000 65535 f\n...\ntrailer <<...>>")。
//   【为什么用 Token 而不是按 20 字节定长跳】规范给的条目是 20 字节, 但现实里存在 19 字节
//   的畸形文件; 按 Token 读(Number Number Keyword)天然容错, 不会因为定长错位而全表崩坏。
// 【入参】impl —— 解析状态; f —— 已打开文件; xrefOff —— 表起始绝对偏移;
//        trailer —— 出参, 表后的 trailer 字典; prevOff —— 出参, /Prev 指向的上一节偏移(无则 0)。
// 【返回值】bool —— true=解析成功。
bool parseXrefClassic(Pdf::Impl* impl, HalFile& f, int64_t xrefOff, Obj& trailer, uint32_t& prevOff) {
  const size_t fs = f.size();
  if (xrefOff < 0 || static_cast<size_t>(xrefOff) >= fs) {
    return false;
  }
  FileRangeSource src(&f, xrefOff, static_cast<uint32_t>(fs - static_cast<size_t>(xrefOff)));
  Lexer lx(&src);
  Tokenizer tk(lx);

  Tok k;
  std::string t;
  if (!tk.next(k, t) || !(k == Tok::Keyword && t == "xref")) {
    return false;
  }
  prevOff = 0;

  for (;;) {
    if (!tk.next(k, t)) {
      return false;
    }
    if (k == Tok::Keyword && t == "trailer") {
      break;
    }
    if (k != Tok::Number) {
      return false;
    }
    const uint32_t startNum = static_cast<uint32_t>(strtoul(t.c_str(), nullptr, 10));
    if (!tk.next(k, t) || k != Tok::Number) {
      return false;
    }
    const uint32_t count = static_cast<uint32_t>(strtoul(t.c_str(), nullptr, 10));
    if (count > 1000000u) {
      return false;
    }
    // 一次性预留: 经典表的 subsection 头是 "start count", 第一节几乎总是 "0 <Size>" ——
    //   在 push 任何条目【之前】先把容量开足, 避免后续翻倍扩容的峰值(详见 reserveXref 注释)。
    reserveXref(impl, static_cast<size_t>(startNum) + static_cast<size_t>(count));
    for (uint32_t i = 0; i < count; ++i) {
      if (!tk.next(k, t) || k != Tok::Number) {
        return false;
      }
      const uint32_t off = static_cast<uint32_t>(strtoul(t.c_str(), nullptr, 10));
      if (!tk.next(k, t) || k != Tok::Number) {
        return false;
      }
      const uint16_t gen = static_cast<uint16_t>(strtoul(t.c_str(), nullptr, 10));
      if (!tk.next(k, t) || k != Tok::Keyword) {
        return false;
      }
      if (t == "n") {
        // 写到内存闸门里: 大文档条目数上万时, 闸门会在堆吃光前停手(返回 false 即丢弃),
        // 保证绝不触发 vector 扩容失败 → abort 的整机重启。
        pushXrefFile(impl, startNum + i, off);
        (void)gen;
      }
      // 'f'(空闲条目)不需要记录。
    }
  }

  if (!parseValue(impl, f, tk, trailer, 0, xrefOff) || trailer.type != ObjType::Dict) {
    return false;
  }
  const Obj* prev = trailer.find("Prev");
  if (prev != nullptr) {
    prevOff = static_cast<uint32_t>(asNum(*prev, 0));
  }
  return true;
}

// 【作用】PNG/TIFF 预测器反变换(PDF 里 FlateDecode + /Predictor 的流必须先还原才能用)。
//   【为什么需要】xref 流几乎都用 /Predictor 12(PNG Up), 图像也常用; 不做反变换拿到的是
//   "差分数据", 直接解释会全错。
// 【入参】row —— 当前行(首字节是预测器类型, 之后是数据), 会被就地改写为还原后的数据;
//        prev —— 上一行还原后的数据(不含预测器字节); bpp —— 每像素字节数; rowBytes —— 数据字节数。
// 【返回值】无。
void undoPredictor(uint8_t* row, const uint8_t* prev, int bpp, int rowBytes) {
  const uint8_t ft = row[0];
  uint8_t* cur = row + 1;
  switch (ft) {
    case 0:  // None
      break;
    case 1:  // Sub: cur[i] += cur[i-bpp]
      for (int i = bpp; i < rowBytes; ++i) {
        cur[i] = static_cast<uint8_t>(cur[i] + cur[i - bpp]);
      }
      break;
    case 2:  // Up: cur[i] += prev[i]
      for (int i = 0; i < rowBytes; ++i) {
        cur[i] = static_cast<uint8_t>(cur[i] + prev[i]);
      }
      break;
    case 3:  // Average: cur[i] += (cur[i-bpp] + prev[i]) / 2
      for (int i = 0; i < rowBytes; ++i) {
        const int left = (i >= bpp) ? cur[i - bpp] : 0;
        cur[i] = static_cast<uint8_t>(cur[i] + ((left + prev[i]) >> 1));
      }
      break;
    case 4:  // Paeth
      for (int i = 0; i < rowBytes; ++i) {
        const int a = (i >= bpp) ? cur[i - bpp] : 0;
        const int b = prev[i];
        const int c = (i >= bpp) ? prev[i - bpp] : 0;
        const int p = a + b - c;
        const int pa = abs(p - a);
        const int pb = abs(p - b);
        const int pc = abs(p - c);
        const int pred = (pa <= pb && pa <= pc) ? a : ((pb <= pc) ? b : c);
        cur[i] = static_cast<uint8_t>(cur[i] + pred);
      }
      break;
    default:
      break;
  }
}

// 【作用】解析 xref 流(PDF 1.5+ 把整张交叉引用表放进一个压缩流里)。
//   流布局: 每行开头 1 字节预测器类型 + Columns 个条目, 每条目 (w1+w2+w3) 字节。
//   字段含义: f1=类型(缺省 1), f2=偏移(type1) 或 对象流号(type2), f3=代号(type1) 或 流内下标(type2)。
// 【入参】impl/f —— 同上; xrefOff —— 该 xref 流对象在文件里的【绝对偏移】(就是 startxref / /Prev
//        给的那个值); trailer —— 出参(就是该流的字典); prevOff —— 出参, /Prev。
// 【返回值】bool —— true=解析成功。
//
//   ⚠️ 早期实现踩过的坑: 这里【不能】走 findXref(objNum) 去查偏移 —— xref 流正是用来【建立】
//   xref 表的那个对象, 查它的时候表里还没有它自己(chicken-and-egg), findXref 必然返回 nullptr,
//   于是所有 PDF 1.5+ 文档都解析失败。startxref / /Prev 已经直接给了绝对偏移, 直接用即可。
bool parseXrefStream(Pdf::Impl* impl, HalFile& f, int64_t xrefOff, Obj& trailer, uint32_t& prevOff) {
  if (xrefOff < 0) {
    return false;
  }
  Obj stm;
  if (!parseIndirectObject(impl, f, xrefOff, stm) || stm.type != ObjType::Stream) {
    LOG_DBG(kTag, "xref stream: object at %ld is not a stream (type=%d)", (long)xrefOff, (int)stm.type);
    return false;
  }
  const Obj* w = stm.find("W");
  if (w == nullptr || w->type != ObjType::Array || w->arr.size() < 3) {
    LOG_DBG(kTag, "xref stream: /W missing or malformed");
    return false;
  }
  const int w1 = static_cast<int>(asNum(w->arr[0], 0));
  const int w2 = static_cast<int>(asNum(w->arr[1], 0));
  const int w3 = static_cast<int>(asNum(w->arr[2], 0));
  const int entryBytes = w1 + w2 + w3;
  if (entryBytes <= 0 || entryBytes > 16) {
    return false;
  }
  LOG_DBG(kTag, "xref stream: W=[%d %d %d] streamOff=%ld len=%u", w1, w2, w3, (long)stm.streamOff,
          (unsigned)stm.streamLen);
  // 【/Columns 缺失怎么办】/Columns 是 xref 流的规范必填项, 但现实文档有漏写的(实测
  //   esp32-p4 数据手册就是)。没有预测器时条目是【平铺】的、与行无关, 列数用不上;
  //   有预测器(>=10)时行边界依赖列数, 缺失就只能放弃这一节 —— 外层会退到全文件扫描兜底。
  const bool hasColumns = (stm.find("Columns") != nullptr);
  int columns = static_cast<int>(dictNum(impl, f, stm, "Columns", 1));
  if (columns <= 0) {
    columns = 1;
  }

  // 一次性预留: /Size 是本流覆盖的对象总数, 在 push 任何条目【之前】先把容量开足,
  //   避免后续翻倍扩容的峰值(详见 reserveXref 注释)。取不到 /Size 时传 0, reserveXref 会直接跳过。
  reserveXref(impl, static_cast<size_t>(dictNum(impl, f, stm, "Size", 0)));

  // /Index [start count ...] 给出本流覆盖的对象号区间; 没有则默认 [0 /Size]。
  std::vector<std::pair<uint32_t, uint32_t>> ranges;
  Obj idxObj;
  if (dictGet(impl, f, stm, "Index", idxObj) && idxObj.type == ObjType::Array) {
    for (size_t i = 0; i + 1 < idxObj.arr.size(); i += 2) {
      ranges.emplace_back(static_cast<uint32_t>(asNum(idxObj.arr[i], 0)),
                          static_cast<uint32_t>(asNum(idxObj.arr[i + 1], 0)));
    }
  } else {
    ranges.emplace_back(0, static_cast<uint32_t>(dictNum(impl, f, stm, "Size", 0)));
  }

  // 预测器参数(PNG 预测器: >=10 时每行前带 1 字节类型)
  int predictor = 1;
  int bpp = 1;
  {
    Obj dpObj;
    if (dictGet(impl, f, stm, "DecodeParms", dpObj) && dpObj.type == ObjType::Dict) {
      predictor = static_cast<int>(dictNum(impl, f, dpObj, "Predictor", 1));
      bpp = static_cast<int>(dictNum(impl, f, dpObj, "BitsPerComponent", 8)) *
            static_cast<int>(dictNum(impl, f, dpObj, "Colors", 1));
      bpp = (bpp + 7) / 8;
      if (bpp <= 0) {
        bpp = 1;
      }
    } else if (stm.find("DecodeParms") == nullptr) {
      // /DecodeParms 也可能是数组(多级滤镜)形态, 这里取第一个元素。
      Obj dpArr;
      if (dictGet(impl, f, stm, "DecodeParms", dpArr) && dpArr.type == ObjType::Array && !dpArr.arr.empty() &&
          dpArr.arr[0].type == ObjType::Dict) {
        predictor = static_cast<int>(dictNum(impl, f, dpArr.arr[0], "Predictor", 1));
        bpp = static_cast<int>(dictNum(impl, f, dpArr.arr[0], "BitsPerComponent", 8)) *
              static_cast<int>(dictNum(impl, f, dpArr.arr[0], "Colors", 1));
        bpp = (bpp + 7) / 8;
        if (bpp <= 0) {
          bpp = 1;
        }
      }
    }
  }
  // 判断本流是否 Flate 压缩(xref 流几乎总是压缩的, 但也允许裸数据)。
  bool useFlateProbe = false;
  {
    const Obj* filter = stm.find("Filter");
    if (filter != nullptr) {
      if (filter->type == ObjType::Name && filter->str == "FlateDecode") {
        useFlateProbe = true;
      } else if (filter->type == ObjType::Array && !filter->arr.empty() && filter->arr[0].type == ObjType::Name &&
                 filter->arr[0].str == "FlateDecode") {
        useFlateProbe = true;
      }
    }
  }

  if (predictor >= 10 && !hasColumns) {
    // 【漏写 /Columns 时怎么推断】解压后字节数必须满足:
    //     total = ceil(N / columns) * (1 + columns * entryBytes)     (每行 1 字节预测器类型)
    //   其中 N 是条目总数(已知)。解压后总长可以【空跑一遍】数出来(不落内存), 于是把
    //   columns 从 1 往上试, 命中该等式的就是列数。这是 O(N) 的试算, 对几万条目也很快。
    //   代价是解压两遍 —— 只在 /Columns 缺失这条罕见路径上发生, 可以接受。
    uint32_t totalEntries = 0;
    for (const auto& rg : ranges) {
      totalEntries += rg.second;
    }
    size_t decompressed = 0;
    {
      // 作用: 用一个临时解压源把字节数出来后立即释放(43KB 状态 + 32KB 窗口随即归还)。
      FlateSource probe(&f, stm.streamOff, stm.streamLen);
      FileRangeSource probeRaw(&f, stm.streamOff, stm.streamLen);
      Source* ps = useFlateProbe ? static_cast<Source*>(&probe) : static_cast<Source*>(&probeRaw);
      if (!useFlateProbe || probe.init()) {
        uint8_t tmp[512];
        for (;;) {
          const int n = ps->read(tmp, static_cast<int>(sizeof(tmp)));
          if (n <= 0) {
            break;
          }
          decompressed += static_cast<size_t>(n);
        }
      }
    }
    int inferred = 0;
    for (int c = 1; c <= 8192 && c <= (int)totalEntries + 1; ++c) {
      const size_t rows = (static_cast<size_t>(totalEntries) + (size_t)c - 1) / (size_t)c;
      if (rows * (size_t)(1 + c * entryBytes) == decompressed) {
        inferred = c;
        break;
      }
    }
    if (inferred <= 0) {
      LOG_DBG(kTag, "xref stream: cannot infer /Columns (bytes=%u)", (unsigned)decompressed);
      return false;
    }
    LOG_DBG(kTag, "xref stream: inferred Columns=%d from %u bytes", inferred, (unsigned)decompressed);
    columns = inferred;
  }

  const int rowBytes = entryBytes * columns;
  const int rowTotal = rowBytes + (predictor >= 10 ? 1 : 0);
  if (rowTotal > 64 * 1024) {
    return false;  // 单行过大: 放弃(防御一次性吃掉整个堆)
  }
  // 条目解析的小工具: 从 entryBytes 字节里按 W=[w1 w2 w3] 拆出三个字段, 并按类型入表。
  //   f1: 1=普通对象(f2=文件偏移); 2=位于对象流(f2=流号, f3=流内下标); 0=空闲(丢弃)。
  auto pushEntry = [&](const uint8_t* ep, uint32_t num) {
    // ⚠️ f1 必须从 0 起算: 规范说"w1==0 时类型缺省为 1", 但 w1>0 时若也从 1 起算,
    //    f1 会变成 256+type, 于是 1/2 两个分支永远不命中 → 整张 xref 表空。踩过。
    uint32_t f1 = 0;
    uint32_t f2 = 0;
    uint32_t f3 = 0;
    if (w1 > 0) {
      for (int b = 0; b < w1; ++b) {
        f1 = (f1 << 8) | ep[b];
      }
    } else {
      f1 = 1;
    }
    for (int b = 0; b < w2; ++b) {
      f2 = (f2 << 8) | ep[w1 + b];
    }
    for (int b = 0; b < w3; ++b) {
      f3 = (f3 << 8) | ep[w1 + w2 + b];
    }
    if (f1 == 1) {
      pushXrefFile(impl, num, f2);
    } else if (f1 == 2) {
      pushXrefStream(impl, num, f2, f3);
    }
  };

  // 解压源(是否 Flate 已在上面判定并存入 useFlateProbe)
  FileRangeSource raw(&f, stm.streamOff, stm.streamLen);
  FlateSource fl(&f, stm.streamOff, stm.streamLen);
  const bool useFlate = useFlateProbe;
  Source* src = useFlate ? static_cast<Source*>(&fl) : static_cast<Source*>(&raw);
  if (useFlate && !fl.init()) {
    return false;
  }

  LOG_DBG(kTag, "xref stream: predictor=%d columns=%d entryBytes=%d ranges=%u", predictor, columns, entryBytes,
          (unsigned)ranges.size());
  for (const auto& rg : ranges) {
    LOG_DBG(kTag, "xref stream: range [%u, +%u)", (unsigned)rg.first, (unsigned)rg.second);
  }

  // ---- 分支 (b): 无预测器 —— 数据就是定长条目的平铺, 顺序读即可(不依赖 /Columns) ----
  if (predictor < 10) {
    const size_t before = impl->xref.size();
    uint8_t ent[16];
    for (const auto& rg : ranges) {
      for (uint32_t n = 0; n < rg.second; ++n) {
        int got = 0;
        while (got < entryBytes) {
          const int r = src->read(ent + got, entryBytes - got);
          if (r <= 0) {
            break;
          }
          got += r;
        }
        if (got < entryBytes) {
          LOG_DBG(kTag, "xref stream: flat read short at n=%u (got=%d)", (unsigned)n, got);
          break;
        }
        pushEntry(ent, rg.first + n);
      }
    }
    LOG_DBG(kTag, "xref stream: flat branch pushed %u entries", (unsigned)(impl->xref.size() - before));
    trailer = stm;
    const Obj* prevO = stm.find("Prev");
    prevOff = (prevO != nullptr) ? static_cast<uint32_t>(asNum(*prevO, 0)) : 0;
    return true;
  }

  // ---- 分支 (a): 有 PNG 预测器 —— 按行处理, 每行 1 字节类型 + Columns 个条目 ----
  // 行缓冲: 预测器需要"上一行还原结果", 故同时保留 cur/prev 两份。
  uint8_t* cur = static_cast<uint8_t*>(malloc(static_cast<size_t>(rowTotal)));
  uint8_t* prev = static_cast<uint8_t*>(malloc(static_cast<size_t>(rowBytes + 1)));
  if (cur == nullptr || prev == nullptr) {
    free(cur);
    free(prev);
    return false;
  }
  memset(prev, 0, static_cast<size_t>(rowBytes + 1));

  size_t rangeIdx = 0;
  uint32_t rangeLeft = ranges.empty() ? 0 : ranges[0].second;
  uint32_t rangeNum = ranges.empty() ? 0 : ranges[0].first;

  while (rangeLeft > 0 || rangeIdx + 1 < ranges.size()) {
    if (rangeLeft == 0) {
      ++rangeIdx;
      if (rangeIdx >= ranges.size()) {
        break;
      }
      rangeNum = ranges[rangeIdx].first;
      rangeLeft = ranges[rangeIdx].second;
      continue;
    }
    // 读满一行(带预测器字节)
    int got = 0;
    while (got < rowTotal) {
      const int n = src->read(cur + got, rowTotal - got);
      if (n <= 0) {
        break;
      }
      got += n;
    }
    if (got <= 0) {
      break;
    }
    undoPredictor(cur, prev + 1, bpp, rowBytes);
    memcpy(prev + 1, cur + 1, static_cast<size_t>(rowBytes));

    const uint8_t* p = cur + 1;
    const int entriesInRow = (got - 1) / entryBytes;
    for (int i = 0; i < entriesInRow && rangeLeft > 0; ++i, --rangeLeft, ++rangeNum) {
      pushEntry(p + i * entryBytes, rangeNum);
    }
  }
  free(cur);
  free(prev);

  trailer = stm;
  const Obj* prevO = stm.find("Prev");
  prevOff = (prevO != nullptr) ? static_cast<uint32_t>(asNum(*prevO, 0)) : 0;
  return true;
}

// 【作用】找到文件尾部的 startxref 偏移。
// 【入参】f —— 已打开文件。【返回值】int64_t —— 偏移; 找不到返回 -1。
int64_t findStartXref(HalFile& f) {
  const size_t fs = f.size();
  constexpr size_t kTail = 2048;
  const size_t from = (fs > kTail) ? (fs - kTail) : 0;
  std::string tail;
  {
    FileRangeSource src(&f, static_cast<int64_t>(from), static_cast<uint32_t>(fs - from));
    uint8_t chunk[256];
    for (;;) {
      const int n = src.read(chunk, static_cast<int>(sizeof(chunk)));
      if (n <= 0) {
        break;
      }
      tail.append(reinterpret_cast<const char*>(chunk), static_cast<size_t>(n));
    }
  }
  const size_t pos = tail.rfind("startxref");
  if (pos == std::string::npos) {
    return -1;
  }
  const char* p = tail.c_str() + pos + 9;
  while (*p && (*p < '0' || *p > '9')) {
    ++p;
  }
  if (*p == 0) {
    return -1;
  }
  return static_cast<int64_t>(strtoul(p, nullptr, 10));
}

// 【作用】递归展开页树(/Root /Pages 的 /Kids 可多层嵌套), 按页序收集页对象号。
// 【入参】impl/f —— 同上; nodeRef —— 当前节点(引用或字典); depth —— 递归深度。
// 【返回值】bool —— true=展开成功。
bool walkPageTree(Pdf::Impl* impl, HalFile& f, const Obj& nodeRef, int depth) {
  if (depth > 32 || impl->pageObjNums.size() > 20000) {
    return false;
  }
  // 栈保护改由上方 depth>32 守卫承担; 不再用 freeStackBytes() 字节守卫(见 parseValue 上方注释)。
  Obj node;
  if (!deref(impl, f, nodeRef, node, 0)) {
    return false;
  }
  const Obj* type = node.find("Type");
  const bool isPage = (type != nullptr && type->type == ObjType::Name && type->str == "Page");

  if (isPage) {
    if (nodeRef.type == ObjType::Ref) {
      impl->pageObjNums.push_back(nodeRef.refNum);
    } else {
      // 页字典内联在 /Kids 里(少见但合法): 记不下对象号, 用 0 占位并由调用方按序取用。
      impl->pageObjNums.push_back(0);
    }
    return true;
  }

  Obj kids;
  if (!dictGet(impl, f, node, "Kids", kids) || kids.type != ObjType::Array) {
    return false;
  }
  for (const auto& kid : kids.arr) {
    if (!walkPageTree(impl, f, kid, depth + 1)) {
      return false;
    }
  }
  return true;
}

// 【作用】从 /Info 字典读标题与作者(都是可选字段, 缺失就留空, 由 getTitle() 回退文件名)。
// 【入参】impl/f —— 同上; infoRef —— trailer 的 /Info 值。
// 【返回值】无。
void readInfo(Pdf::Impl* impl, HalFile& f, const Obj& infoRef) {
  Obj info;
  if (!deref(impl, f, infoRef, info, 0) || info.type != ObjType::Dict) {
    return;
  }
  Obj v;
  if (dictGet(impl, f, info, "Title", v) && v.type == ObjType::Str) {
    impl->title = v.str;
  }
  if (dictGet(impl, f, info, "Author", v) && v.type == ObjType::Str) {
    impl->author = v.str;
  }
}

}  // namespace

// =====================================================================
// 8. 内容流解释器: 把 PDF 绘图算子画到帧缓冲(保版式)
// =====================================================================

// 2D 仿射矩阵 [a b c d e f], PDF 约定: x' = a*x + c*y + e, y' = b*x + d*y + f。
struct Mat {
  float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
};

// 【作用】矩阵相乘 m × n(PDF 的 cm 算子语义)。
// 【入参】m/n —— 两个仿射矩阵。【返回值】Mat —— 乘积。
Mat matMul(const Mat& m, const Mat& n) {
  Mat r;
  r.a = m.a * n.a + m.b * n.c;
  r.b = m.a * n.b + m.b * n.d;
  r.c = m.c * n.a + m.d * n.c;
  r.d = m.c * n.b + m.d * n.d;
  r.e = m.e * n.a + m.f * n.c + n.e;
  r.f = m.e * n.b + m.f * n.d + n.f;
  return r;
}

// 解释器的可变状态(图形状态栈的一个条目)。
struct GState {
  Mat ctm;        // 当前变换矩阵(用户空间 → 设备空间)
  Mat tm;         // 文本矩阵
  Mat tlm;        // 文本行矩阵(T* 与 Td 的基准)
  float fontSize = 0;
  float charSpacing = 0;
  float wordSpacing = 0;
  float horizScale = 100;
  float rise = 0;
  float leading = 0;
  float grayFill = 0;    // 0=黑
  float grayStroke = 0;
  std::string fontName;  // 当前 Tf 选中的资源名
};

// JPEG 解码上下文: 让 JPEGDEC 直接从 PDF 文件内的字节区间取数据, 不必先把图抠进内存。
struct JpegCtx {
  HalFile* file = nullptr;
  int64_t start = 0;
  uint32_t len = 0;
  uint32_t pos = 0;
  GfxRenderer* renderer = nullptr;
  int dstX = 0;  // 目标矩形(屏上)左上角
  int dstY = 0;
  int dstW = 0;
  int dstH = 0;
  int imgW = 0;  // 原图尺寸(由 JPEGDEC::getWidth/getHeight 填), 供最近邻缩放用
  int imgH = 0;
};

// 【作用】JPEGDEC 的读回调: 从 PDF 的 [start, start+len) 区间读(把该区间当成一个"小文件")。
int32_t jpegReadCb(JPEGFILE* pFile, uint8_t* pBuf, int32_t iLen) {
  auto* c = static_cast<JpegCtx*>(pFile->fHandle);
  if (c == nullptr || c->pos >= c->len) {
    return 0;
  }
  int32_t n = static_cast<int32_t>(c->len - c->pos);
  if (n > iLen) {
    n = iLen;
  }
  if (!c->file->seek(static_cast<size_t>(c->start + c->pos))) {
    return 0;
  }
  const int got = c->file->read(pBuf, static_cast<size_t>(n));
  if (got <= 0) {
    return 0;
  }
  c->pos += static_cast<uint32_t>(got);
  return got;
}

// 【作用】JPEGDEC 的定位回调: 位置是相对"小文件"起点的。
int32_t jpegSeekCb(JPEGFILE* pFile, int32_t iPosition) {
  auto* c = static_cast<JpegCtx*>(pFile->fHandle);
  if (c == nullptr) {
    return 0;
  }
  c->pos = (iPosition < 0) ? 0 : static_cast<uint32_t>(iPosition);
  if (c->pos > c->len) {
    c->pos = c->len;
  }
  return static_cast<int32_t>(c->pos);
}

// [2026-09-10] 灰度→1-bit 二值化的两种策略。
//   默认走【简单阈值】 (kPdfDitherThreshold=96), 漫画白底+黑线条最干净; 用户/二次开发想恢复抖动,
//   编译期给 Pdf.cpp 加 -DPDF_DITHER_BAYER 即可。
//
//   - 简单阈值 (gray < kPdfDitherThreshold 即 96 → 黑): 实测《阿衰》整页 (PyMuPDF 2x 渲染 1191x1684)
//     灰度均值 186.9、中位 238, 直方图峰值在 224+ 占 53% (白底), 阈值 96 让 78% 像素判白 =
//     背景 + 浅灰 + "夜空"深灰, 22% 描边+深色网点判黑, 漫画视觉白底黑线条 + 仅人物最深轮廓。
//     阈值选 96 不是 128/160 的理由: 漫画场景常有"夜空/暗调背景" (gray 100-160), 阈值 ≥128 会把
//     这些判黑成大块黑色遮住人物 (用户截图就是这个症状); 96 把"夜空"判白, 人物清晰可读。
//     描边在传统黑白漫画里通常 gray < 50 (纯墨水), 96 不会丢描边; 若以后遇到浅墨水描边的漫画,
//     可上调到 112/128。
//
//   - Bayer 8x8 有序抖动 (历史方案, -DPDF_DITHER_BAYER 启用): 阈值表 [0..63] * 4 + 2 → [2..254],
//     位置相关矩阵, 无状态、零额外内存。原意是给照片/插图保留"中间调错觉",
//     但 e-ink 1-bit 本就无法显示真灰度——对漫画这种"已带规则灰阶"的图像,
//     Bayer 把灰色背景按 8x8 模式打成均匀棋盘格 (实测 31% 黑像素 + 规则分布 → 用户视觉: "密密麻麻黑块"),
//     反而比简单阈值更难读。这是为什么默认关掉。
//     抖动的局限: 任何"位置相关阈值表"对均匀灰度的大块区域都会产生规则图案 (这是数学, 不是 bug),
//     Floyd-Steinberg 跨 MCU 行需 error state, JPEGDEC 回调粒度下难维持。
static constexpr uint8_t kPdfDitherThreshold = 96;  // 简单阈值模式下的灰度门限

static constexpr uint8_t kBayer8x8[8][8] = {
    { 0, 32,  8, 40,  2, 34, 10, 42},
    {48, 16, 56, 24, 50, 18, 58, 26},
    {12, 44,  4, 36, 14, 46,  6, 38},
    {60, 28, 52, 20, 62, 30, 54, 22},
    { 3, 35, 11, 43,  1, 33,  9, 41},
    {51, 19, 59, 27, 49, 17, 57, 25},
    {15, 47,  7, 39, 13, 45,  5, 37},
    {63, 31, 55, 23, 61, 29, 53, 21},
};

// 【作用】JPEGDEC 的绘制回调: 一个 MCU 块解码完就调一次, 把 8bit 灰度按阈值画成黑白点,
//        并按"目标矩形/原图尺寸"的比例缩放落到帧缓冲。
// 【入参】pDraw —— 本次块的信息(x/y 是块左上角在原图中的坐标, pPixels 是该块的灰度字节阵列)。
// 【返回值】int —— 1 继续, 0 中止。
int jpegDrawCb(JPEGDRAW* pDraw) {
  auto* c = static_cast<JpegCtx*>(pDraw->pUser);
  if (c == nullptr || c->renderer == nullptr || c->dstW <= 0 || c->dstH <= 0) {
    return 1;
  }
  if (c->imgW <= 0 || c->imgH <= 0) {
    return 1;
  }
  const uint8_t* px = reinterpret_cast<const uint8_t*>(pDraw->pPixels);
  const int stride = pDraw->iWidth;  // 缓冲行距(可能大于 iWidthUsed)
  for (int r = 0; r < pDraw->iHeight; ++r) {
    const int sy = pDraw->y + r;
    if (sy >= c->imgH) {
      break;
    }
    // 最近邻缩放: 原图坐标 sy → 目标行 ty
    const int ty = c->dstY + (sy * c->dstH) / c->imgH;
#ifdef PDF_DITHER_BAYER
    // [2026-09-10] 抖动模式 (-DPDF_DITHER_BAYER): 阈值按原图坐标 (sy, sx) 取矩阵
    //   位置相关、无状态, 跨回调/跨页都自洽。注意对漫画灰背景会产生规则棋盘格,
    //   默认关闭, 仅适合照片/插图且用户能接受 e-ink 1-bit 抖动错觉的场景。
    const uint8_t* bayerRow = kBayer8x8[sy & 7];
#endif
    for (int col = 0; col < pDraw->iWidthUsed; ++col) {
      const int sx = pDraw->x + col;
      if (sx >= c->imgW) {
        break;
      }
      const uint8_t gray = px[r * stride + col];
      // 阈值化: 默认固定 160 (漫画白底+黑线条); -DPDF_DITHER_BAYER 启用时改用 bayer[sy][sx]*4+2。
      //   偏置 +2 保证 gray=0 仍判黑 (否则 0 会"漏黑"); 阈值映射 [2, 254]: 255 > 1 判白 ✓。
#ifdef PDF_DITHER_BAYER
      const uint8_t threshold = static_cast<uint8_t>(bayerRow[sx & 7] * 4 + 2);
#else
      const uint8_t threshold = kPdfDitherThreshold;
#endif
      if (gray <= threshold) {
        const int tx = c->dstX + (sx * c->dstW) / c->imgW;
        c->renderer->drawPixel(tx, ty, true);
      }
    }
  }
  return 1;
}

namespace {

// [2026-09-10] 扫描第 1 页所有图片 XObject, 复用 jpegPool_ + jpegReadCb/jpegSeekCb 流式检测
//   progressive JPEG 数量(详见 Pdf::scanAndCountProgressiveImages 头文件注释)。
//   本函数只调 JPEGDEC::open()+getJPEGType() 不调 decode, 因此 draw 回调即使传了也不会触发;
//   同时也不写任何帧缓冲(只 read+seek)。单图 < 5ms (SD 一次 seek + 数次 read 拿 SOF 段)。
//   【为什么放在这个 namespace】getObjByNum / JpegCtx / jpegReadCb / jpegSeekCb 都在前面 namespace
//   里, 放这里能直接调用而不必额外前向声明。
int Pdf::Impl::scanFirstPageForProgressive() {
  if (!loaded || pageObjNums.empty()) {
    return -1;  // 未 load 或无页
  }

  // 作用: Storage.openFileForRead("PDF", path, &f) —— 打开 PDF 文件得到 HalFile 句柄。
  //   局部变量出作用域自动析构关文件。
  HalFile f;
  if (!openFile(f)) {
    return -1;
  }

  // 拿第 0 页的 page dict(下标 0 = 物理第 1 页)。
  Obj page;
  if (!getObjByNum(this, f, pageObjNums[0], page)) {
    return 0;  // 拿不到页(损坏) — 视作无 progressive, 让用户进阅读器自己看到空白
  }
  if (page.type != ObjType::Dict && page.type != ObjType::Stream) {
    return 0;
  }

  // page.Resources.XObject 是 dict, value 是 /Image 的流对象引用。
  //   Resources 可能嵌套 Form XObject(罕见), 这里只扫顶层。
  const Obj* resources = page.find("Resources");
  if (resources == nullptr || resources->type != ObjType::Dict) {
    return 0;
  }
  const Obj* xobjects = resources->find("XObject");
  if (xobjects == nullptr || xobjects->type != ObjType::Dict) {
    return 0;
  }

  // 确保 jpegPool_ 已分配(否则无法检测 SOF)。分配失败 = 堆不足, 返回 0 不阻塞用户。
  if (!jpegPool_) {
    jpegPool_ = makeUniqueNoThrow<JPEGDEC>();
    if (!jpegPool_) {
      return 0;
    }
  }

  int count = 0;
  for (const auto& kv : xobjects->dict) {
    // kv.first = XObject 名(如 "Im0"); kv.second 通常是 Ref, 也可能是直接 dict/stream。
    Obj xobj;
    if (kv.second.type == ObjType::Ref) {
      // 作用: getObjByNum(impl, f, refNum, out) → bool, 自动处理 xref 定位 + ObjStm 解包。
      if (!getObjByNum(this, f, kv.second.refNum, xobj)) {
        continue;
      }
    } else {
      xobj = kv.second;
    }

    // 只关心 /Image(忽略 /Form 等)。
    const Obj* subtype = xobj.find("Subtype");
    if (subtype == nullptr || subtype->type != ObjType::Name || subtype->str != "Image") {
      continue;
    }

    // 只关心 DCTDecode(其他 Filter 不归本函数管)。
    //   数组形式: [/A85 /DCT] —— 取 arr[0] 仍是 DCTDecode (PDF 允许多级 filter, 这里只关心最外层)。
    const Obj* filter = xobj.find("Filter");
    bool isDCT = false;
    if (filter != nullptr) {
      if (filter->type == ObjType::Name && filter->str == "DCTDecode") {
        isDCT = true;
      } else if (filter->type == ObjType::Array && !filter->arr.empty() && filter->arr[0].type == ObjType::Name &&
                 filter->arr[0].str == "DCTDecode") {
        isDCT = true;
      }
    }
    if (!isDCT) {
      continue;
    }

    if (xobj.type != ObjType::Stream || xobj.streamLen == 0) {
      continue;
    }

    // 流式 SOF 检测: JPEGDEC::open() 内部会 seek+read 几次拿 SOI/SOF marker 决定格式/尺寸,
    //   我们紧接着 getJPEGType() 读 JPEG_MODE_PROGRESSIVE 标志, 立刻 close 不调 decode。
    //   整个过程 SD IO < 10KB, 堆零分配(jpegPool_ 复用)。
    JpegCtx ctx;
    ctx.file = &f;
    ctx.start = xobj.streamOff;
    ctx.len = xobj.streamLen;
    ctx.pos = 0;
    // ctx.renderer/dstX/Y/W/H 留默认 0 —— open() 不调 draw 回调, 不读这些字段。

    JPEGDEC* jpeg = jpegPool_.get();
    // 作用: JPEGDEC::open(fHandle, iDataSize, close, read, seek, draw) -> int
    //   1=open 成功(已读完 SOF, 知道格式/尺寸); 0=open 失败(JPEG 头坏/数据截断)。
    if (jpeg->open(&ctx, xobj.streamLen, nullptr, jpegReadCb, jpegSeekCb, jpegDrawCb) == 1) {
      if (jpeg->getJPEGType() == JPEG_MODE_PROGRESSIVE) {
        count++;
      }
      jpeg->close();  // 作用: memset 复位 + 清状态, jpegPool_ 复用故下次还能用
    }
  }

  return count;
}

}  // namespace

namespace {

// 【作用】把一个流对象(经 Flate 解压)读成字符串, 用于解析 ToUnicode CMap 这类小流。
// 【入参】impl/f —— 同上; stm —— 流对象; maxBytes —— 上限(防御异常大的流吃光堆); out —— 出参。
// 【返回值】bool —— true=读到内容。
// 【内存纪律】不能直接往 std::string 里逐块 append —— 它的内部增长走会抛异常的 operator new,
//   实机堆紧时直接 abort。改为: 先读进 nothrow 缓冲, 再一次性 assign(此时空间已验证够)。
//   峰值 = 缓冲 + 字符串两块同时活着, 故缓冲上限按"最大连续块的一半"预算。
bool readStreamToString(Pdf::Impl* impl, HalFile& f, const Obj& stm, size_t maxBytes, std::string& out) {
  (void)impl;
  out.clear();
  if (stm.type != ObjType::Stream || stm.streamLen == 0) {
    return false;
  }
  FileRangeSource raw(&f, stm.streamOff, stm.streamLen);
  FlateSource fl(&f, stm.streamOff, stm.streamLen);
  bool useFlate = false;
  const Obj* filter = stm.find("Filter");
  if (filter != nullptr) {
    if (filter->type == ObjType::Name && filter->str == "FlateDecode") {
      useFlate = true;
    } else if (filter->type == ObjType::Array && !filter->arr.empty() && filter->arr[0].type == ObjType::Name &&
               filter->arr[0].str == "FlateDecode") {
      useFlate = true;
    }
  }
  Source* s = useFlate ? static_cast<Source*>(&fl) : static_cast<Source*>(&raw);
  if (useFlate && !fl.init()) {
    return false;
  }
  // SD 预解压模式(数据已在 SD 临时文件里, 读它不需要堆缓冲): 峰值只有最终字符串一块,
  //   预算可以放宽到 largest-12KB(堆模式是"缓冲+字符串"两块同活, 只能 largest/2)。
  //   大 ToUnicode CMap(>10KB)只有这条路能完整读进来, 否则被截断 → 中文映射残缺丢字。
  if (useFlate && fl.isSdBacked()) {
    size_t cap = maxBytes;
    const size_t largest = largestFreeBlock();
    if (largest < 14u * 1024u) {
      return false;  // 连字符串本体都放不下
    }
    if (cap > largest - 12u * 1024u) {
      cap = largest - 12u * 1024u;
    }
    // resize 一次性分配(峰值仅此一块), 读满为止再缩回实际长度(shrink 不 realloc)。
    out.resize(cap);
    size_t used = 0;
    while (used < cap) {
      const int n = s->read(reinterpret_cast<uint8_t*>(&out[used]), static_cast<int>(cap - used));
      if (n <= 0) {
        break;
      }
      used += static_cast<size_t>(n);
    }
    out.resize(used);
    return used > 0;
  }
  size_t cap = maxBytes;
  const size_t largest = largestFreeBlock();
  const size_t budget = (largest > 18u * 1024u) ? (largest / 2 - 8u * 1024u) : 0u;
  if (cap > budget) {
    cap = budget;  // 堆紧时截短(超大 ToUnicode 只取前半, 字体映射部分可用, 优于崩溃)
  }
  if (cap < 1024) {
    return false;
  }
  auto buf = makeUniqueNoThrow<uint8_t[]>(cap);
  if (buf == nullptr) {
    return false;
  }
  size_t used = 0;
  while (used < cap) {
    const int n = s->read(buf.get() + used, static_cast<int>(cap - used));
    if (n <= 0) {
      break;
    }
    used += static_cast<size_t>(n);
  }
  if (used == 0) {
    return false;
  }
  out.assign(reinterpret_cast<const char*>(buf.get()), used);
  return true;
}

// 【作用】从十六进制串 "<0041>" 解析出整数(1~4 字节; 2 字节是 PDF 字符码的常见形态)。
// 【入参】s —— 指向 '<' 的指针; out —— 出参数值; outLen —— 出参, 字节宽度。
// 【返回值】bool —— true=解析成功。
bool parseHexToken(const char* s, uint32_t& out, int& outLen) {
  if (s == nullptr || *s != '<') {
    return false;
  }
  ++s;
  uint32_t v = 0;
  int nibbles = 0;
  while (*s && *s != '>' && nibbles < 8) {
    int hv = -1;
    if (*s >= '0' && *s <= '9') {
      hv = *s - '0';
    } else if (*s >= 'a' && *s <= 'f') {
      hv = *s - 'a' + 10;
    } else if (*s >= 'A' && *s <= 'F') {
      hv = *s - 'A' + 10;
    }
    if (hv < 0) {
      break;
    }
    v = (v << 4) | static_cast<uint32_t>(hv);
    ++nibbles;
    ++s;
  }
  if (nibbles == 0) {
    return false;
  }
  out = v;
  outLen = (nibbles + 1) / 2;
  return true;
}

// 【作用】解析字体的 /ToUnicode CMap, 得到"字符码 → Unicode"映射。
//   【为什么它最关键】现代 PDF(尤其 Type0/CID 与子集字体)的字符码往往是私有编码,
//   没有 ToUnicode 就只能解出一堆乱码; 有了它才能正确还原文字(含中文)。
//   【只取单码映射】bfchar 天然是单码; bfrange 只在跨度 <= 256 时展开, 避免为超大 CID 段
//   申请海量内存(本项目内存 300KB 是硬上限)。
// 【入参】impl/f —— 同上; fontDict —— 字体字典; map —— 出参映射表。
// 【返回值】bool —— true=拿到至少一条映射。
bool buildToUnicode(Pdf::Impl* impl, HalFile& f, const Obj& fontDict, CodeMap& map) {
  Obj tu;
  if (!dictGet(impl, f, fontDict, "ToUnicode", tu) || tu.type != ObjType::Stream) {
    return false;
  }
  std::string cmap;
  if (!readStreamToString(impl, f, tu, 64 * 1024, cmap)) {
    return false;
  }
  map.map.clear();

  // beginbfchar ... endbfchar: 每项是 "<src> <dst>"
  size_t p = 0;
  for (;;) {
    p = cmap.find("beginbfchar", p);
    if (p == std::string::npos) {
      break;
    }
    const size_t end = cmap.find("endbfchar", p);
    const size_t stop = (end == std::string::npos) ? cmap.size() : end;
    size_t q = p + 11;
    while (q < stop) {
      // 内存闸门: 映射表 4096 条(32KB)封顶。CMap 是逐条 push 的, 不在增长路上拦的话,
      // 恶意/畸形文件能在"截断保护"生效前就把堆吃光(-fno-exceptions 下直接 abort)。
      if (map.map.size() >= 4096) {
        break;
      }
      const size_t lt = cmap.find('<', q);
      if (lt == std::string::npos || lt >= stop) {
        break;
      }
      uint32_t code = 0;
      int codeLen = 0;
      if (!parseHexToken(cmap.c_str() + lt, code, codeLen)) {
        break;
      }
      const size_t gt = cmap.find('>', lt);
      if (gt == std::string::npos || gt >= stop) {
        break;
      }
      const size_t lt2 = cmap.find('<', gt);
      if (lt2 == std::string::npos || lt2 >= stop) {
        break;
      }
      uint32_t uni = 0;
      int uniLen = 0;
      if (!parseHexToken(cmap.c_str() + lt2, uni, uniLen)) {
        break;
      }
      map.map.emplace_back(code, uni);
      const size_t gt2 = cmap.find('>', lt2);
      if (gt2 == std::string::npos) {
        break;
      }
      q = gt2 + 1;
    }
    p = (end == std::string::npos) ? cmap.size() : end + 9;
  }

  // beginbfrange ... endbfrange: 每项是 "<lo> <hi> <dstStart>"
  p = 0;
  for (;;) {
    p = cmap.find("beginbfrange", p);
    if (p == std::string::npos) {
      break;
    }
    const size_t end = cmap.find("endbfrange", p);
    const size_t stop = (end == std::string::npos) ? cmap.size() : end;
    size_t q = p + 12;
    while (q < stop) {
      // 内存闸门: 同 bfchar。bfrange 更危险 —— 每条最多展开 257 条, 不拦的话
      // 64KB 的 CMap 最坏能展开出上百万条映射(~9MB), 设备上必 abort。
      if (map.map.size() >= 4096) {
        break;
      }
      size_t lt = cmap.find('<', q);
      if (lt == std::string::npos || lt >= stop) {
        break;
      }
      uint32_t lo = 0, hi = 0, dst = 0;
      int l1 = 0, l2 = 0, l3 = 0;
      if (!parseHexToken(cmap.c_str() + lt, lo, l1)) {
        break;
      }
      size_t gt = cmap.find('>', lt);
      if (gt == std::string::npos || gt >= stop) {
        break;
      }
      lt = cmap.find('<', gt);
      if (lt == std::string::npos || lt >= stop) {
        break;
      }
      if (!parseHexToken(cmap.c_str() + lt, hi, l2)) {
        break;
      }
      gt = cmap.find('>', lt);
      if (gt == std::string::npos || gt >= stop) {
        break;
      }
      lt = cmap.find('<', gt);
      if (lt == std::string::npos || lt >= stop) {
        break;
      }
      if (!parseHexToken(cmap.c_str() + lt, dst, l3)) {
        break;
      }
      const uint32_t span = (hi >= lo) ? (hi - lo) : 0;
      if (span <= 256) {
        for (uint32_t i = 0; i <= span; ++i) {
          map.map.emplace_back(lo + i, dst + i);
        }
      }
      const size_t gt2 = cmap.find('>', lt);
      if (gt2 == std::string::npos) {
        break;
      }
      q = gt2 + 1;
    }
    p = (end == std::string::npos) ? cmap.size() : end + 10;
  }

  // 上限保护: 映射表过大时截断(优先保住前面的, 通常就是常用字符)。
  if (map.map.size() > 4096) {
    map.map.resize(4096);
  }
  return !map.map.empty();
}

// 内容流解释器: 逐算子执行, 把 PDF 页画到帧缓冲。
struct Interp {
  Pdf::Impl* impl = nullptr;
  HalFile* file = nullptr;
  GfxRenderer* renderer = nullptr;
  PdfFontPicker picker = nullptr;
  const Obj* resources = nullptr;
  GState gs;
  std::vector<GState> gstack;
  float scale = 1.0f;
  int canvasW = 0;
  int canvasH = 0;
  uint32_t opCount = 0;
  uint32_t decodeDeadline = 0;  // 单页解码超时戳(millis()+kMaxPageDecodeMs), 0=不限时
  // 调试计数器(定位"页面只有线没有字"这类问题用; 稳定后可整体删除)
  uint32_t dbgTf = 0, dbgTj = 0, dbgDrawn = 0, dbgSmall = 0, dbgOff = 0, dbgDo = 0, dbgForm = 0;
  int formDepth = 0;  // Form XObject 递归深度(防循环嵌套打爆栈)

  // 【作用】把 PDF 字符码按字体编码解成 UTF-8 文本。
  // 【入参】raw —— 内容流里的原始字符串字节; fontDict —— 当前字体字典;
  //        twoByte —— true=Type0/CID(两字节一码), false=简单字体(单字节一码);
  //        map —— 该字体的 ToUnicode 映射(可能为空); out —— 出参 UTF-8 文本。
  // 【返回值】无。
  void decodeText(const std::string& raw, bool twoByte, const CodeMap& map, std::string& out) {
    out.clear();
    const size_t n = raw.size();
    if (twoByte) {
      for (size_t i = 0; i + 1 < n; i += 2) {
        const uint32_t code = (static_cast<uint32_t>(static_cast<uint8_t>(raw[i])) << 8) |
                              static_cast<uint32_t>(static_cast<uint8_t>(raw[i + 1]));
        const uint32_t uni = map.lookup(code);
        // 有 ToUnicode 就用它; 否则退到"取低字节按 WinAnsi 解"(多数西文子集字体这样能读)。
        appendUtf8(out, (uni != 0xFFFFFFFFu) ? uni : mapLowByte(static_cast<uint8_t>(raw[i + 1])));
      }
    } else {
      for (size_t i = 0; i < n; ++i) {
        const uint32_t code = static_cast<uint8_t>(raw[i]);
        const uint32_t uni = map.lookup(code);
        appendUtf8(out, (uni != 0xFFFFFFFFu) ? uni : mapLowByte(static_cast<uint8_t>(raw[i])));
      }
    }
  }

  // 【作用】单字节字符码 → Unicode(默认走 WinAnsi; 未定义槽位回退成码值本身)。
  static uint32_t mapLowByte(uint8_t c) {
    if (c < 0x80) {
      return c;
    }
    const uint16_t u = kWinAnsiHigh[c - 0x80];
    return (u != 0) ? u : c;
  }

  // 【作用】显示一段文字: 算出设备坐标 → 选字号档 → drawText → 推进文本矩阵。
  // 【入参】raw —— 内容流原始字节; twoByte —— 是否双字节编码; map —— ToUnicode 映射。
  // 【返回值】无。
  void showText(const std::string& raw, bool twoByte, const CodeMap& map) {
    if (picker == nullptr || raw.empty()) {
      return;
    }
    std::string utf8;
    decodeText(raw, twoByte, map, utf8);
    if (utf8.empty()) {
      return;
    }
    // 文本渲染矩阵: Trm = [fontSize*hs/100, 0, 0, fontSize, 0, rise] × TM × CTM
    Mat trm;
    trm.a = gs.fontSize * (gs.horizScale / 100.0f);
    trm.d = gs.fontSize;
    trm.e = 0;
    trm.f = gs.rise;
    trm = matMul(trm, gs.tm);
    trm = matMul(trm, gs.ctm);

    const float sizePx = (trm.d < 0 ? -trm.d : trm.d);
    if (sizePx < 4.0f) {
      ++dbgSmall;
      return;  // 太小(缩到看不清): 直接跳过, 省算力也避免画成一团黑
    }
    const int dx = static_cast<int>(trm.e);
    const int dy = static_cast<int>(trm.f);
    if (dx < -64 || dy < -64 || dx > canvasW + 64 || dy > canvasH + 64) {
      ++dbgOff;
      return;  // 页外: 不画
    }
    ++dbgDrawn;
    const int fontId = picker(sizePx, false);
    // 作用: GfxRenderer::drawText(fontId, x, y, ...) 里 y 是【文本框顶部】(内部 yPos = y + ascender
    //       才是基线, 见 GfxRenderer.cpp:592); 而 PDF 的 Tm/Td 给的是【基线原点】。
    //       若直接把 dy 传进去, 每行文字都会比原位置低一个 ascender(12pt 约 9px、18pt 约 14px),
    //       正文会整体压到下一行的位置。故这里先减去 ascender 把基线换算成顶边。
    const int ascender = renderer->getFontAscenderSize(fontId);
    // 作用: GfxRenderer::drawText(fontId, x, y, text, black=true, style) —— 按 UTF-8 绘制文本。
    renderer->drawText(fontId, dx, dy - ascender, utf8.c_str(), true, EpdFontFamily::REGULAR);

    // 推进: 用实际渲染宽度换算回文本空间的位移(替代字体没有 PDF 的 /Widths, 只能实测)。
    const int w = renderer->getTextWidth(fontId, utf8.c_str(), EpdFontFamily::REGULAR);
    const float advanceTextSpace = (gs.fontSize > 0.01f) ? ((static_cast<float>(w) / scale) / gs.fontSize) : 0.0f;
    gs.tm.e += advanceTextSpace;
  }

  // 【作用】渐进式 JPEG 占位: 画一个边框 + 两行提示文字, 取代"静默白屏"。
  //   JPEGDEC 只支持 Baseline JPEG, 对 Progressive(SOF2) decode() 必返回 0 → 整块空白、且页面其余内容照常显示。
  //   与其让图像区域留白让人误以为文件损坏, 不如显式画出"设备不支持"的标记(框+文字)。
  // 【入参】x/y/w/h —— 图像在屏幕上的目标矩形(来自 CTM 变换后的包围盒, 单位 px)。
  // 【返回值】无。
  void drawProgressivePlaceholder(int x, int y, int w, int h) {
    // 作用: GfxRenderer::drawRect(x, y, w, h, black=true) —— 画出图像区域的边框, 标明"此处本应是一张图"。
    renderer->drawRect(x, y, w, h, true);
    // 作用: picker(sizePx, false) —— 选一个适配 12px 档的字号(与 showText 同一套字号档机制)。
    const int fontId = picker(12, false);
    if (fontId < 0) {
      return;  // 无可用字号: 仅保留边框, 至少标出图像区域
    }
    // 作用: GfxRenderer::getFontAscenderSize(fontId) -> int —— 取该字体基线到顶边的高度, 用于摆放文字。
    const int asc = renderer->getFontAscenderSize(fontId);
    const char* lines[2] = {"Progressive JPEG", "not supported"};
    // 两行整体在框内垂直居中; 行距取 ascender 的 1.25 倍。
    const int lineAdv = asc + (asc >> 2);
    int tyTop = y + (h - lineAdv * 2) / 2;
    if (tyTop < y + 2) {
      tyTop = y + 2;  // 框太矮放不下: 贴顶摆放
    }
    for (int i = 0; i < 2; ++i) {
      // 作用: GfxRenderer::getTextWidth(fontId, text, style) -> int —— 量出文字像素宽, 用于水平居中。
      const int tw = renderer->getTextWidth(fontId, lines[i], EpdFontFamily::REGULAR);
      int tx = x + (w - tw) / 2;
      if (tx < x + 2) {
        tx = x + 2;  // 文字比框宽: 贴左摆放, 允许溢出
      }
      // 作用: GfxRenderer::drawText(fontId, x, y, text, black=true, style) —— y 即文本框顶边, 直接摆放。
      renderer->drawText(fontId, tx, tyTop, lines[i], true, EpdFontFamily::REGULAR);
      tyTop += lineAdv;
    }
  }

  // 【作用】绘制图像 XObject: DCTDecode 走 JPEGDEC; FlateDecode 走原始位图(1/8/24 位深)。
  // 【入参】xobj —— 图像 XObject(流对象)。
  // 【返回值】无。
  void drawImage(const Obj& xobj) {
    if (xobj.type != ObjType::Stream) {
      return;
    }
    const double iw = dictNum(impl, *file, xobj, "Width", 0);
    const double ih = dictNum(impl, *file, xobj, "Height", 0);
    if (iw <= 0 || ih <= 0) {
      return;
    }
    // 图像空间是单位方块 [0,1]×[0,1] 经 CTM 映射到设备(见 PDF 规范 8.9)。
    //   【为什么不直接取 a/d/e/f】页面的初始 CTM 可能带负的 d(翻 Y 轴)甚至 90° 旋转矩阵,
    //   此时 a/d 不再等于宽高、e/f 也不再是左上角。稳妥做法是【变换单位方形的四个角再取包围盒】,
    //   旋转/翻轴都能得到正确的屏幕矩形, 且锚点恒为屏幕上的左上角(与逐行自上而下的输出一致)。
    float cxs[4];
    float cys[4];
    const float uu[4] = {0.0f, 1.0f, 1.0f, 0.0f};
    const float vv[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    for (int i = 0; i < 4; ++i) {
      cxs[i] = gs.ctm.a * uu[i] + gs.ctm.c * vv[i] + gs.ctm.e;
      cys[i] = gs.ctm.b * uu[i] + gs.ctm.d * vv[i] + gs.ctm.f;
    }
    float x0f = cxs[0];
    float x1f = cxs[0];
    float y0f = cys[0];
    float y1f = cys[0];
    for (int i = 1; i < 4; ++i) {
      if (cxs[i] < x0f) x0f = cxs[i];
      if (cxs[i] > x1f) x1f = cxs[i];
      if (cys[i] < y0f) y0f = cys[i];
      if (cys[i] > y1f) y1f = cys[i];
    }
    int dstX = static_cast<int>(x0f);
    int dstY = static_cast<int>(y0f);
    int dstW = static_cast<int>(x1f - x0f);
    int dstH = static_cast<int>(y1f - y0f);
    if (dstW <= 0 || dstH <= 0) {
      dstW = static_cast<int>(iw);
      dstH = static_cast<int>(ih);
    }
    if (dstY > canvasH || dstY + dstH < 0) {
      return;  // 整块在页外
    }

    const Obj* filter = xobj.find("Filter");
    std::string fname;
    if (filter != nullptr) {
      if (filter->type == ObjType::Name) {
        fname = filter->str;
      } else if (filter->type == ObjType::Array && !filter->arr.empty() && filter->arr[0].type == ObjType::Name) {
        fname = filter->arr[0].str;
      }
    }

    if (fname == "DCTDecode") {
      // 作用: JPEGDEC + 自定义 read/seek 回调 —— 直接从 PDF 文件里的 [streamOff, +streamLen)
      //       区间解 JPEG, 不必先把整张图抠进内存(无 PSRAM 下这是能解大图的关键)。
      JpegCtx ctx;
      ctx.file = file;
      ctx.start = xobj.streamOff;
      ctx.len = xobj.streamLen;
      ctx.pos = 0;
      ctx.renderer = renderer;
      ctx.dstX = dstX;
      ctx.dstY = dstY;
      ctx.dstW = dstW;
      ctx.dstH = dstH;
      // 作用: 复用 impl_->jpegPool_ 里的 JPEGDEC 对象(impl_ 构造/renderPage 入口一次性 new, 跨页复用)。
      //   原因: JPEGDEC 实例含 ~17.6KB 内联缓冲(usHuffAC 8KB + usUnalignedPixels 4KB + Huffman/MCU 表),
      //   无 PSRAM 设备堆碎片化(largest 跌到 <17KB)时每页现 new 必失败 → 整页 JPEG 画不出、页面空白。
      //   open() 内部会 memset(&_jpeg,0,sizeof(JPEGIMAGE)) 完整复位, 复用完全安全。
      JPEGDEC* jpeg = impl->jpegPool_.get();
      if (jpeg == nullptr) {
        // [2026-09-07] 池未分配(堆始终挤不出 17.6KB 连续块): 整张 JPEG 一个点都画不上,
        //   而 drawImage 直接 return, 上层 runPageContents 依旧返回 ok=true → 页面空白。
        //   这是"翻到某页一片空白、图出不来"的头号静默失败点, 必须记 ERR。
        LOG_ERR(kTag, "image: DCTDecode out of memory (%dx%d free=%u largest=%u)", static_cast<int>(iw),
                static_cast<int>(ih), static_cast<unsigned>(totalFreeHeap()),
                static_cast<unsigned>(largestFreeBlock()));
        return;
      }
      // 作用: JPEGDEC::open(fHandle, iDataSize, close, read, seek, draw) -> int
      //   fHandle 会原样传给回调(这里放 JpegCtx), iDataSize 告诉解码器"小文件"总长。
      if (jpeg->open(reinterpret_cast<void*>(&ctx), static_cast<int>(xobj.streamLen), nullptr, jpegReadCb,
                     jpegSeekCb, jpegDrawCb) == 1) {
        // 作用: getJPEGType() -> int, 返回 JPEG_MODE_BASELINE(0) 或 JPEG_MODE_PROGRESSIVE(1)。
        //   渐进式 JPEG(SOF2, ucMode=0xC2) 固件的 JPEGDEC 不支持(只支持 Baseline Huffman), decode() 必返回 0 → 白屏。
        //   这里在解码前提前识别, 改画占位框+提示文案, 避免"静默白屏"让用户误以为文件损坏。
        if (jpeg->getJPEGType() == JPEG_MODE_PROGRESSIVE) {
          LOG_ERR(kTag, "image: progressive JPEG (SOF2) unsupported by JPEGDEC, drawing placeholder (%dx%d)",
                  static_cast<int>(iw), static_cast<int>(ih));
          jpeg->close();
          drawProgressivePlaceholder(dstX, dstY, dstW, dstH);
          return;
        }
        // 作用: setPixelType(EIGHT_BIT_GRAYSCALE) —— 每像素输出 1 字节灰度, 由回调二值化。
        jpeg->setPixelType(EIGHT_BIT_GRAYSCALE);
        jpeg->setUserPointer(&ctx);
        ctx.imgW = jpeg->getWidth();
        ctx.imgH = jpeg->getHeight();
        // 作用: decode(x, y, options) -> int, 1=成功 / 0=失败。失败同样是"静默白页":
        //   渐进式 JPEG、流被截断、堆不足都会返回 0, 必须记下来否则无从定位。
        const int dr = jpeg->decode(0, 0, 0);
        if (dr == 0) {
          LOG_ERR(kTag, "image: DCTDecode decode failed (%dx%d off=%u len=%u free=%u)", static_cast<int>(iw),
                  static_cast<int>(ih), static_cast<unsigned>(xobj.streamOff),
                  static_cast<unsigned>(xobj.streamLen), static_cast<unsigned>(totalFreeHeap()));
        }
        jpeg->close();
      } else {
        LOG_ERR(kTag, "image: DCTDecode open failed (%dx%d off=%u len=%u)", static_cast<int>(iw),
                static_cast<int>(ih), static_cast<unsigned>(xobj.streamOff),
                static_cast<unsigned>(xobj.streamLen));
      }
      return;
    }

    if (fname == "FlateDecode" || fname.empty()) {
      drawFlateImage(xobj, static_cast<int>(iw), static_cast<int>(ih), dstX, dstY, dstW, dstH);
      return;
    }
    // LZWDecode / CCITTFaxDecode / JBIG2Decode 等暂不支持: 跳过(不影响其余内容)。
    //   同样升为 ERR —— 页面空白而日志一片安静, 就无法判断是"堆不够"还是"编码不支持"。
    LOG_ERR(kTag, "image: unsupported filter %s (%dx%d)", fname.c_str(), static_cast<int>(iw),
            static_cast<int>(ih));
  }

  // 【作用】绘制 FlateDecode 原始位图(支持 1/8/24 位深, DeviceGray/RGB)。
  //   【逐行处理】不整图进内存: 一次只解一行(含预测器还原), 画完即弃。
  // 【入参】xobj —— 图像流; iw/ih —— 原图尺寸; dstX..dstH —— 目标矩形。
  // 【返回值】无。
  void drawFlateImage(const Obj& xobj, int iw, int ih, int dstX, int dstY, int dstW, int dstH) {
    const int bpc = static_cast<int>(dictNum(impl, *file, xobj, "BitsPerComponent", 8));
    Obj csObj;
    std::string cs = "DeviceGray";
    if (dictGet(impl, *file, xobj, "ColorSpace", csObj) && csObj.type == ObjType::Name) {
      cs = csObj.str;
    }
    const int channels = (cs == "DeviceRGB") ? 3 : ((cs == "DeviceCMYK") ? 4 : 1);
    const int rowBytes = (iw * bpc * channels + 7) / 8;

    int predictor = 1;
    int bpp = 1;
    Obj dpObj;
    if (dictGet(impl, *file, xobj, "DecodeParms", dpObj) && dpObj.type == ObjType::Dict) {
      predictor = static_cast<int>(dictNum(impl, *file, dpObj, "Predictor", 1));
      bpp = (static_cast<int>(dictNum(impl, *file, dpObj, "BitsPerComponent", 8)) *
             static_cast<int>(dictNum(impl, *file, dpObj, "Colors", 1)) + 7) / 8;
      if (bpp <= 0) {
        bpp = 1;
      }
    }

    FlateSource fl(file, xobj.streamOff, xobj.streamLen);
    FileRangeSource raw(file, xobj.streamOff, xobj.streamLen);
    bool useFlate = true;
    const Obj* filter = xobj.find("Filter");
    if (filter == nullptr) {
      useFlate = false;
    }
    Source* src = useFlate ? static_cast<Source*>(&fl) : static_cast<Source*>(&raw);
    if (useFlate && !fl.init()) {
      // [2026-09-07] 补日志: Flate 流 init 失败(三级降级全挂)曾是【完全静默】的 return,
      //   表现为"整页空白、图不出来"而日志一句没有, 无从判断是堆不够还是流损坏。
      LOG_ERR(kTag, "image: FlateDecode init failed (%dx%d off=%u len=%u free=%u largest=%u)",
              iw, ih, static_cast<unsigned>(xobj.streamOff), static_cast<unsigned>(xobj.streamLen),
              static_cast<unsigned>(totalFreeHeap()), static_cast<unsigned>(largestFreeBlock()));
      return;
    }

    const bool hasPred = (predictor >= 10);
    const int need = rowBytes + (hasPred ? 1 : 0);
    if (need > 32 * 1024) {
      LOG_ERR(kTag, "image: FlateDecode row too large (%d bytes, %dx%d)", need, iw, ih);
      return;  // 单行过大: 放弃
    }
    uint8_t* row = static_cast<uint8_t*>(malloc(static_cast<size_t>(need)));
    uint8_t* prev = static_cast<uint8_t*>(malloc(static_cast<size_t>(rowBytes + 1)));
    if (row == nullptr || prev == nullptr) {
      LOG_ERR(kTag, "image: FlateDecode row alloc failed (need=%d free=%u largest=%u)", need,
              static_cast<unsigned>(totalFreeHeap()), static_cast<unsigned>(largestFreeBlock()));
      free(row);
      free(prev);
      return;
    }
    memset(prev, 0, static_cast<size_t>(rowBytes + 1));

    for (int y = 0; y < ih; ++y) {
      int got = 0;
      while (got < need) {
        const int n = src->read(row + got, need - got);
        if (n <= 0) {
          break;
        }
        got += n;
      }
      if (got <= 0) {
        break;
      }
      const uint8_t* p = hasPred ? (row + 1) : row;
      if (hasPred) {
        undoPredictor(row, prev + 1, bpp, rowBytes);
        memcpy(prev + 1, row + 1, static_cast<size_t>(rowBytes));
        p = row + 1;
      }
      const int ty = dstY + (y * dstH) / ih;
      if (ty < 0 || ty >= canvasH) {
        continue;
      }
      for (int x = 0; x < iw; ++x) {
        int gray = 0;
        if (bpc == 1) {
          const int bit = (p[x >> 3] >> (7 - (x & 7))) & 1;
          // 1 位深: PDF 默认 bit=0 表示"索引 0"; DeviceGray 下索引 0=黑, 故取反成"亮度"。
          gray = bit ? 255 : 0;
        } else if (bpc == 8) {
          if (channels >= 3) {
            const uint8_t* rgb = p + x * channels;
            gray = (rgb[0] * 77 + rgb[1] * 150 + rgb[2] * 29) >> 8;
          } else {
            gray = p[x];
          }
        } else {
          gray = 255;  // 其它位深(2/4/16)暂不支持, 当白处理
        }
        // [2026-09-10] 与 jpegDrawCb 共用同一阈值方案: 默认固定 160 (漫画白底+黑线条);
        //   -DPDF_DITHER_BAYER 启用时改用 bayer[y][x]*4+2 (对漫画灰背景产生规则棋盘格, 默认关闭)。
        //   FlateDecode 路径无中间 JPEG 解码, 这里拿到的是直接的灰度 (或 RGB→灰度), 同样按"白底黑线条"原则二值化。
#ifdef PDF_DITHER_BAYER
        const uint8_t* bayerRow = kBayer8x8[y & 7];
        const uint8_t threshold = static_cast<uint8_t>(bayerRow[x & 7] * 4 + 2);
#else
        const uint8_t threshold = kPdfDitherThreshold;
#endif
        if (gray <= threshold) {
          const int tx = dstX + (x * dstW) / iw;
          if (tx >= 0 && tx < canvasW) {
            renderer->drawPixel(tx, ty, true);
          }
        }
      }
    }
    free(row);
    free(prev);
  }

  // 【作用】取资源字典里某个子字典(如 /Font、/XObject), 自动解引用。
  // 【入参】name —— 子字典名; out —— 出参。【返回值】bool —— true=取到。
  bool getResDict(const char* name, Obj& out) const {
    if (resources == nullptr) {
      return false;
    }
    return dictGet(impl, *file, *resources, name, out);
  }

  // 【作用】取当前 Tf 选中的字体字典, 并判断它是不是双字节(Type0)字体。
  // 【入参】out —— 出参字体字典; twoByte —— 出参是否双字节。
  // 【返回值】bool —— true=取到字体。
  bool getFontDict(Obj& out, bool& twoByte) {
    twoByte = false;
    if (gs.fontName.empty()) {
      return false;
    }
    Obj fonts;
    if (!getResDict("Font", fonts) || fonts.type != ObjType::Dict) {
      return false;
    }
    const Obj* f = fonts.find(gs.fontName.c_str());
    if (f == nullptr) {
      return false;
    }
    if (!deref(impl, *file, *f, out, 0)) {
      return false;
    }
    const Obj* sub = out.find("Subtype");
    if (sub != nullptr && sub->type == ObjType::Name && sub->str == "Type0") {
      twoByte = true;
    }
    return true;
  }
};

}  // namespace

// =====================================================================
// 9. 内容流算子执行(把 token 流转成绘制调用)
// =====================================================================

namespace {

// 【作用】构造"纯平移"矩阵 [1 0 0 1 tx ty](Td / TD / T* 的语义)。
// 【入参】tx/ty —— 文本空间里的位移。【返回值】Mat —— 平移矩阵。
Mat matTranslate(float tx, float ty) {
  Mat m;
  m.e = tx;
  m.f = ty;
  return m;
}

// 算子操作数栈深度: PDF 单算子最多 6 个数值(cm / Tm), 取 12 留一倍富余。
constexpr int kMaxOperand = 12;

// 【作用】把用户空间的两点连线画出来(经 CTM 变换到屏幕)。用于 l / c 等路径描边。
//   【为什么这里就画, 而不是收集整条路径再 f/S】本实现不保留路径对象(省内存), 而
//   表格线/下划线这类元素在内容流里几乎都是"划完即描边", 直接画在视觉上等价。
// 【入参】ip —— 解释器状态; x0/y0, x1/y1 —— 用户空间的两点。
// 【返回值】无。
void drawUserLine(Interp& ip, float x0, float y0, float x1, float y1) {
  const float sx0 = ip.gs.ctm.a * x0 + ip.gs.ctm.c * y0 + ip.gs.ctm.e;
  const float sy0 = ip.gs.ctm.b * x0 + ip.gs.ctm.d * y0 + ip.gs.ctm.f;
  const float sx1 = ip.gs.ctm.a * x1 + ip.gs.ctm.c * y1 + ip.gs.ctm.e;
  const float sy1 = ip.gs.ctm.b * x1 + ip.gs.ctm.d * y1 + ip.gs.ctm.f;
  ip.renderer->drawLine(static_cast<int>(sx0), static_cast<int>(sy0), static_cast<int>(sx1),
                        static_cast<int>(sy1), true);
}

// 【作用】填充一个用户空间矩形(re + f)。
//   【为什么要判灰阶】e-ink 只有黑白, PDF 常见的"浅灰/浅黄底纹"若一律涂黑会把整片文字
//   埋掉。这里只在填充色足够深(grayFill <= 0.35)时才真涂黑, 浅色底一律跳过保留白纸。
// 【入参】ip —— 解释器状态; x/y/w/h —— 用户空间矩形。【返回值】无。
void fillUserRect(Interp& ip, float x, float y, float w, float h) {
  if (ip.gs.grayFill > 0.35f) {
    return;
  }
  const float sx0 = ip.gs.ctm.a * x + ip.gs.ctm.c * y + ip.gs.ctm.e;
  const float sy0 = ip.gs.ctm.b * x + ip.gs.ctm.d * y + ip.gs.ctm.f;
  const float sx1 = ip.gs.ctm.a * (x + w) + ip.gs.ctm.c * (y + h) + ip.gs.ctm.e;
  const float sy1 = ip.gs.ctm.b * (x + w) + ip.gs.ctm.d * (y + h) + ip.gs.ctm.f;
  int rx = static_cast<int>(sx0 < sx1 ? sx0 : sx1);
  int ry = static_cast<int>(sy0 < sy1 ? sy0 : sy1);
  int rw = static_cast<int>(sx0 < sx1 ? (sx1 - sx0) : (sx0 - sx1));
  int rh = static_cast<int>(sy0 < sy1 ? (sy1 - sy0) : (sy0 - sy1));
  if (rw <= 0 || rh <= 0) {
    return;
  }
  if (rx > ip.canvasW || ry > ip.canvasH || rx + rw < 0 || ry + rh < 0) {
    return;
  }
  ip.renderer->fillRect(rx, ry, rw, rh, true);
}

// 【作用】描边一个用户空间矩形(re + S)。
// 【入参】同 fillUserRect。【返回值】无。
void strokeUserRect(Interp& ip, float x, float y, float w, float h) {
  const float sx0 = ip.gs.ctm.a * x + ip.gs.ctm.c * y + ip.gs.ctm.e;
  const float sy0 = ip.gs.ctm.b * x + ip.gs.ctm.d * y + ip.gs.ctm.f;
  const float sx1 = ip.gs.ctm.a * (x + w) + ip.gs.ctm.c * (y + h) + ip.gs.ctm.e;
  const float sy1 = ip.gs.ctm.b * (x + w) + ip.gs.ctm.d * (y + h) + ip.gs.ctm.f;
  const int rx = static_cast<int>(sx0 < sx1 ? sx0 : sx1);
  const int ry = static_cast<int>(sy0 < sy1 ? sy0 : sy1);
  const int rw = static_cast<int>(sx0 < sx1 ? (sx1 - sx0) : (sx0 - sx1));
  const int rh = static_cast<int>(sy0 < sy1 ? (sy1 - sy0) : (sy0 - sy1));
  if (rw <= 0 || rh <= 0) {
    return;
  }
  ip.renderer->drawRect(rx, ry, rw, rh, true);
}

// 【作用】执行 Form XObject(/Subtype /Form 的流对象, 见 PDF 规范 8.10)。
//   很多排版软件(InDesign/FrameMaker 等)把整页正文包进 Form 里, 页面 /Contents 只有
//   "q ... /Fm0 Do Q" 一句 —— 不执行 Form 就会整页没字。语义: 隐式 q/Q 括号(图形状态
//   保存恢复), CTM = Form /Matrix × 当前 CTM, /Resources 缺省继承外层。
// 【入参】impl/f —— 解析状态与文件; ip —— 解释器; form —— Form XObject 流对象。
// 【返回值】无。
void execFormXObject(Pdf::Impl* impl, HalFile& f, Interp& ip, const Obj& form);

// 【作用】执行一段已解压内容流的算子流。
//   【主循环形态】PDF 是"操作数在前、算子在后"的后缀式语言: 先把数字/名字/字符串/数组攒进
//   操作数栈, 遇到关键字算子时取用并清空。这里按关键字分派到对应动作。
// 【入参】impl/f —— 解析状态与文件; ip —— 解释器(持有图形状态与绘制目标); tk —— token 流。
// 【返回值】bool —— true=至少执行过一个算子(说明这确实是内容流)。
bool runOperators(Pdf::Impl* impl, HalFile& f, Interp& ip, Tokenizer& tk) {
  double ops[kMaxOperand];
  int nops = 0;
  std::string strBuf;   // 最近一个字符串操作数(Tj / ' / ")
  bool haveStr = false;
  std::string nameBuf;  // 最近一个名字操作数(Tf 的字体名 / Do 的 XObject 名)
  bool haveName = false;
  Obj arrBuf;           // 最近一个数组操作数(TJ)
  bool haveArr = false;
  // 当前字体的 ToUnicode 缓存: Tf 往往会重复出现同一字体名, 每次都重解 CMap 太贵。
  std::string curFont;
  CodeMap curMap;
  bool curTwoByte = false;
  // 路径绘制的临时状态(不进 GState: 本实现不保留完整路径对象)。
  float cpx = 0;
  float cpy = 0;
  bool rectPending = false;
  float rectX = 0;
  float rectY = 0;
  float rectW = 0;
  float rectH = 0;

  bool ran = false;
  for (;;) {
    if (ip.opCount >= kMaxOperators) {
      // [2026-09-09] 算子数触顶 = 页面被【截断】(只渲染了前 kMaxOperators 个算子, 后半页没画)。
      //   这是"页面显示不全"而非"解析失败", 必须标记降级 → 上层 PdfReaderActivity 走 skip-cache
      //   分支(有墨点但不落盘), 否则半渲染页会被 memcpy 固化成永久残图(见本文件 :340 判定)。
      LOG_ERR(kTag, "content stream: operator limit reached (%u ops, ran=%d), page truncated",
              static_cast<unsigned>(ip.opCount), ran);
      impl->lastPageDegraded = true;
      break;
    }
    // [2026-09-09] 单页解码时间预算: 防止病态 PDF(单页百万算子但画面不可见)卡死 174s。
    //   与上面算子数预算互补 —— 某些页算子不多但每个极慢也会冻屏, 必须用"耗时"兜底。
    //   freeStackBytes 是历史低水位不会回弹, 这里用本次解码实际耗时判定, 超时即截断降级。
    if (ip.decodeDeadline != 0 && millis() >= ip.decodeDeadline) {
      LOG_ERR(kTag, "content stream: decode time budget exceeded (~%u ms), page truncated",
              static_cast<unsigned>(kMaxPageDecodeMs));
      impl->lastPageDegraded = true;
      ran = true;  // 让 runPageContents 返回 true, 走"降级空屏 + 不落缓存"分支而非"无内容"报错
      break;
    }
    ++ip.opCount;

    Tok kind;
    std::string text;
    if (!tk.next(kind, text)) {
      break;
    }
    if (kind == Tok::Number) {
      if (nops < kMaxOperand) {
        ops[nops] = strtod(text.c_str(), nullptr);
      }
      ++nops;
      continue;
    }
    if (kind == Tok::Name) {
      nameBuf = text;
      haveName = true;
      continue;
    }
    if (kind == Tok::Str) {
      strBuf = text;
      haveStr = true;
      continue;
    }
    if (kind == Tok::ArrOpen || kind == Tok::DictOpen) {
      // 作用: parseValue(...) —— 把 [ ... ] / << ... >> 整体读成 Array/Dict 对象
      //   (TJ 的混合数组、BDC/DP 的属性字典走这里)。
      //   ⚠️ parseValue 期望【由它自己】读到起始的 '['/'<<' —— 而上面主循环已经把这个
      //   Token 消费掉了, 必须先退回, 否则它会从数组的第一个元素开始解析, 整体错位
      //   (实测 esp32-p4 数据手册所有 TJ 都因此 haveArr=false, 整页没字)。
      tk.pushBack(kind, text);
      Obj a;
      parseValue(impl, f, tk, a, 0, 0);
      if (a.type == ObjType::Array) {
        arrBuf = std::move(a);
        haveArr = true;
      }
      continue;
    }
    if (kind != Tok::Keyword) {
      continue;
    }

    ran = true;
    const std::string& op = text;

    if (op == "q") {
      // 作用: q —— 保存图形状态(压栈)。栈深限 16, 防止畸形文件无限增长。
      ip.gstack.push_back(ip.gs);
      if (ip.gstack.size() > 16) {
        ip.gstack.erase(ip.gstack.begin());
      }
    } else if (op == "Q") {
      if (!ip.gstack.empty()) {
        ip.gs = ip.gstack.back();
        ip.gstack.pop_back();
      }
    } else if (op == "cm") {
      if (nops >= 6) {
        Mat m;
        m.a = static_cast<float>(ops[0]);
        m.b = static_cast<float>(ops[1]);
        m.c = static_cast<float>(ops[2]);
        m.d = static_cast<float>(ops[3]);
        m.e = static_cast<float>(ops[4]);
        m.f = static_cast<float>(ops[5]);
        ip.gs.ctm = matMul(m, ip.gs.ctm);
      }
    } else if (op == "BT") {
      ip.gs.tm = Mat();
      ip.gs.tlm = Mat();
    } else if (op == "ET") {
      // 结束文本对象: 无状态需要收尾。
    } else if (op == "Tf") {
      if (nops >= 1 && haveName) {
        ++ip.dbgTf;
        ip.gs.fontSize = static_cast<float>(ops[0]);
        if (nameBuf != curFont) {
          curFont = nameBuf;
          ip.gs.fontName = nameBuf;
          Obj fd;
          bool two = false;
          if (ip.getFontDict(fd, two)) {
            curTwoByte = two;
            if (!buildToUnicode(impl, f, fd, curMap)) {
              curMap.map.clear();  // 没有 ToUnicode: 退化到内置编码表(见 decodeText)
            }
          } else {
            curTwoByte = false;
            curMap.map.clear();
          }
        }
      }
    } else if (op == "Td" || op == "TD") {
      if (nops >= 2) {
        // 作用: TD 与 Td 唯一区别是 TD 会把 -ty 设为行距(leading)。
        if (op == "TD") {
          ip.gs.leading = static_cast<float>(-ops[1]);
        }
        const Mat tr = matTranslate(static_cast<float>(ops[0]), static_cast<float>(ops[1]));
        ip.gs.tm = matMul(tr, ip.gs.tlm);
        ip.gs.tlm = ip.gs.tm;
      }
    } else if (op == "Tm") {
      if (nops >= 6) {
        ip.gs.tm.a = static_cast<float>(ops[0]);
        ip.gs.tm.b = static_cast<float>(ops[1]);
        ip.gs.tm.c = static_cast<float>(ops[2]);
        ip.gs.tm.d = static_cast<float>(ops[3]);
        ip.gs.tm.e = static_cast<float>(ops[4]);
        ip.gs.tm.f = static_cast<float>(ops[5]);
        ip.gs.tlm = ip.gs.tm;
      }
    } else if (op == "T*") {
      const Mat tr = matTranslate(0.0f, -ip.gs.leading);
      ip.gs.tm = matMul(tr, ip.gs.tlm);
      ip.gs.tlm = ip.gs.tm;
    } else if (op == "TL") {
      if (nops >= 1) ip.gs.leading = static_cast<float>(ops[0]);
    } else if (op == "Tc") {
      if (nops >= 1) ip.gs.charSpacing = static_cast<float>(ops[0]);
    } else if (op == "Tw") {
      if (nops >= 1) ip.gs.wordSpacing = static_cast<float>(ops[0]);
    } else if (op == "Tz") {
      if (nops >= 1) ip.gs.horizScale = static_cast<float>(ops[0]);
    } else if (op == "Ts") {
      if (nops >= 1) ip.gs.rise = static_cast<float>(ops[0]);
    } else if (op == "Tj") {
      ++ip.dbgTj;
      if (haveStr) ip.showText(strBuf, curTwoByte, curMap);
    } else if (op == "TJ") {
      ++ip.dbgTj;
      if (ip.dbgTj == 1) {
        LOG_DBG(kTag, "TJ#1 haveArr=%d arrSize=%u font='%s' twoByte=%d", haveArr ? 1 : 0,
                haveArr ? (unsigned)arrBuf.arr.size() : 0u, curFont.c_str(), curTwoByte ? 1 : 0);
        if (haveArr) {
          for (size_t i = 0; i < arrBuf.arr.size() && i < 6; ++i) {
            LOG_DBG(kTag, "  arr[%u] type=%d strLen=%u", (unsigned)i, (int)arrBuf.arr[i].type,
                    (unsigned)arrBuf.arr[i].str.size());
          }
        }
      }
      if (haveArr) {
        for (const auto& e : arrBuf.arr) {
          if (e.type == ObjType::Int || e.type == ObjType::Real) {
            // 数字项: 以"千分之一文本空间单位"表示的水平回拉量(负数=字距收紧)。
            ip.gs.tm.e -= static_cast<float>(e.num) / 1000.0f;
          } else if (e.type == ObjType::Str) {
            ip.showText(e.str, curTwoByte, curMap);
          }
        }
      }
    } else if (op == "'") {
      const Mat tr = matTranslate(0.0f, -ip.gs.leading);
      ip.gs.tm = matMul(tr, ip.gs.tlm);
      ip.gs.tlm = ip.gs.tm;
      if (haveStr) ip.showText(strBuf, curTwoByte, curMap);
    } else if (op == "\"") {
      if (nops >= 2) {
        ip.gs.wordSpacing = static_cast<float>(ops[0]);
        ip.gs.charSpacing = static_cast<float>(ops[1]);
      }
      const Mat tr = matTranslate(0.0f, -ip.gs.leading);
      ip.gs.tm = matMul(tr, ip.gs.tlm);
      ip.gs.tlm = ip.gs.tm;
      if (haveStr) ip.showText(strBuf, curTwoByte, curMap);
    } else if (op == "Do") {
      ++ip.dbgDo;
      if (haveName) {
        Obj xo;
        if (ip.getResDict("XObject", xo) && xo.type == ObjType::Dict) {
          const Obj* x = xo.find(nameBuf.c_str());
          if (x != nullptr) {
            Obj xobj;
            if (deref(impl, f, *x, xobj, 0)) {
              // XObject 分两种: Image(位图)与 Form(子内容流)。Form 必须递归执行,
              // 否则 InDesign/FrameMaker 之类排版软件产出的 PDF 整页没字。
              const Obj* st = xobj.find("Subtype");
              const bool isForm = (st != nullptr && st->type == ObjType::Name && st->str == "Form");
              if (isForm) {
                execFormXObject(impl, f, ip, xobj);
              } else {
                ip.drawImage(xobj);
              }
            }
          }
        }
      }
    } else if (op == "m") {
      if (nops >= 2) {
        cpx = static_cast<float>(ops[0]);
        cpy = static_cast<float>(ops[1]);
      }
    } else if (op == "l") {
      if (nops >= 2) {
        const float nx = static_cast<float>(ops[0]);
        const float ny = static_cast<float>(ops[1]);
        drawUserLine(ip, cpx, cpy, nx, ny);
        cpx = nx;
        cpy = ny;
      }
    } else if (op == "c" || op == "v" || op == "y") {
      // 作用: 三次贝塞尔 —— 本实现用"起点→终点"的直线近似(曲线细节在 300dpi 以下影响极小)。
      if (nops >= 6) {
        const float nx = static_cast<float>(ops[4]);
        const float ny = static_cast<float>(ops[5]);
        drawUserLine(ip, cpx, cpy, nx, ny);
        cpx = nx;
        cpy = ny;
      }
    } else if (op == "re") {
      if (nops >= 4) {
        rectPending = true;
        rectX = static_cast<float>(ops[0]);
        rectY = static_cast<float>(ops[1]);
        rectW = static_cast<float>(ops[2]);
        rectH = static_cast<float>(ops[3]);
      }
    } else if (op == "f" || op == "F" || op == "f*") {
      if (rectPending) {
        fillUserRect(ip, rectX, rectY, rectW, rectH);
      }
      rectPending = false;
    } else if (op == "S" || op == "s") {
      if (rectPending) {
        strokeUserRect(ip, rectX, rectY, rectW, rectH);
      }
      rectPending = false;
    } else if (op == "n") {
      rectPending = false;  // n = "不绘制"(常用于配合 W n 设置裁剪区)
    } else if (op == "g" || op == "G") {
      if (nops >= 1) ip.gs.grayFill = static_cast<float>(ops[0]);
    } else if (op == "rg") {
      if (nops >= 3) {
        ip.gs.grayFill = static_cast<float>(ops[0]) * 0.299f + static_cast<float>(ops[1]) * 0.587f +
                         static_cast<float>(ops[2]) * 0.114f;
      }
    } else if (op == "sc" || op == "scn") {
      if (nops >= 3) {
        ip.gs.grayFill = static_cast<float>(ops[0]) * 0.299f + static_cast<float>(ops[1]) * 0.587f +
                         static_cast<float>(ops[2]) * 0.114f;
      } else if (nops >= 1) {
        ip.gs.grayFill = static_cast<float>(ops[0]);
      }
    } else if (op == "BI") {
      // 内联图像: BI <dict> ID <二进制> EI。本实现不支持, 需要把这段整个跳过去,
      //   否则二进制数据会被当成算子解析, 画出乱七八糟的东西。
      for (;;) {
        Tok k2;
        std::string t2;
        if (!tk.next(k2, t2)) break;
        if (k2 == Tok::Keyword && t2 == "ID") break;
      }
      for (;;) {
        Tok k2;
        std::string t2;
        if (!tk.next(k2, t2)) break;
        if (k2 == Tok::Keyword && t2 == "EI") break;
      }
    } else {
      // 其余算子(BDC/EMC/gs/cs/CS/SC/i/J/j/M/d/ri/sh/d0/d1/W/W*/BX/EX/Tr 等)不影响
      //   本实现的"黑白保版式"输出, 统一忽略。
    }

    nops = 0;
    haveStr = false;
    haveName = false;
    haveArr = false;
  }
  return ran;
}

// 【作用】把【一个】内容流对象解压并解释执行。
// 【入参】impl/f —— 解析状态与文件; ip —— 解释器; stm —— 内容流对象。
// 【返回值】bool —— true=执行了内容。
bool runOneStream(Pdf::Impl* impl, HalFile& f, Interp& ip, const Obj& stm) {
  if (stm.type != ObjType::Stream || stm.streamLen == 0) {
    return false;
  }
  // 判断是否 Flate: /Filter 可能是 Name, 也可能是数组(多级滤镜时只看第一个)。
  bool useFlate = false;
  const Obj* filter = stm.find("Filter");
  if (filter != nullptr) {
    if (filter->type == ObjType::Name && filter->str == "FlateDecode") {
      useFlate = true;
    } else if (filter->type == ObjType::Array && !filter->arr.empty() && filter->arr[0].type == ObjType::Name &&
               filter->arr[0].str == "FlateDecode") {
      useFlate = true;
    }
  }
  FlateSource fl(&f, stm.streamOff, stm.streamLen);
  FileRangeSource raw(&f, stm.streamOff, stm.streamLen);
  Source* src = useFlate ? static_cast<Source*>(&fl) : static_cast<Source*>(&raw);
  if (useFlate && !fl.init()) {
    // 三级(SD 临时/流式/one-shot)全失败(堆碎片化/耗尽): 记下来带堆实况, 别再静默吞掉 ——
    // 实机排查"零算子/整页空白"时这是第一现场(具体死在哪一级看 flate: 开头的日志)。
    LOG_INF(kTag, "content stream: inflate unavailable, off=%u len=%u largest=%u free=%u",
            static_cast<unsigned>(stm.streamOff), static_cast<unsigned>(stm.streamLen),
            static_cast<unsigned>(largestFreeBlock()), static_cast<unsigned>(totalFreeHeap()));
    // [2026-09-09] 标记本页为"降级渲染": 内容流没解开, 后续的 Do(Form XObject / 图像)仍可能
    //   画出残余内容(实机表现为整页只剩左上角一小块), 于是 renderPage 照常返回 true、帧缓冲
    //   照常有墨点 —— 若不标记, 这张坏图会被 savePageBmp 落进 SD, 之后每次翻页都 memcpy 它,
    //   一次性故障被永久固化。调用方用 Pdf::lastPageDegraded() 读取并拒绝落缓存。
    impl->lastPageDegraded = true;
    return false;
  }
  Lexer lx(src);
  Tokenizer tk(lx);
  return runOperators(impl, f, ip, tk);
}

// 【作用】执行 Form XObject(见函数头部注释与规范 8.10)。
// 【入参】impl/f —— 解析状态与文件; ip —— 解释器; form —— Form XObject 流对象。
// 【返回值】无。
void execFormXObject(Pdf::Impl* impl, HalFile& f, Interp& ip, const Obj& form) {
  if (form.type != ObjType::Stream) {
    return;
  }
  if (ip.formDepth > 8) {
    return;  // 嵌套过深: 放弃(Form 引 Form 打环的病态文件)
  }
  ++ip.dbgForm;
  // 隐式 q/Q: Form 内对图形状态(含 CTM)的一切修改都不外泄。
  const GState outerGs = ip.gs;
  const Obj* outerRes = ip.resources;

  // 新 CTM = /Matrix × 外层 CTM(/Matrix 缺省为单位阵)。
  const Obj* mtx = form.find("Matrix");
  if (mtx != nullptr && mtx->type == ObjType::Array && mtx->arr.size() >= 6) {
    Mat m;
    m.a = static_cast<float>(mtx->arr[0].num);
    m.b = static_cast<float>(mtx->arr[1].num);
    m.c = static_cast<float>(mtx->arr[2].num);
    m.d = static_cast<float>(mtx->arr[3].num);
    m.e = static_cast<float>(mtx->arr[4].num);
    m.f = static_cast<float>(mtx->arr[5].num);
    ip.gs.ctm = matMul(m, ip.gs.ctm);
  }

  // Form 自带 /Resources 就用它, 否则继承页面的(指针指回外层即可)。
  Obj resLocal;
  const Obj* r = form.find("Resources");
  if (r != nullptr && deref(impl, f, *r, resLocal, 0)) {
    ip.resources = &resLocal;
  }

  ++ip.formDepth;
  runOneStream(impl, f, ip, form);
  --ip.formDepth;

  ip.gs = outerGs;
  ip.resources = outerRes;
}

// 【作用】执行一页的 /Contents(可能是单个流, 也可能是流的数组 —— 大文档常见切分)。
// 【入参】impl/f —— 解析状态与文件; ip —— 解释器; page —— 页字典。
// 【返回值】bool —— true=至少解释了一个流。
bool runPageContents(Pdf::Impl* impl, HalFile& f, Interp& ip, Obj& page) {
  Obj contents;
  if (!dictGet(impl, f, page, "Contents", contents)) {
    return false;
  }
  bool any = false;
  if (contents.type == ObjType::Array) {
    // 数组形态: 多个流【按数组顺序拼接】成一个逻辑内容流。
    for (auto& e : contents.arr) {
      Obj s;
      if (deref(impl, f, e, s, 0) && runOneStream(impl, f, ip, s)) {
        any = true;
      }
    }
    return any;
  }
  Obj s;
  if (!deref(impl, f, contents, s, 0)) {
    return false;
  }
  return runOneStream(impl, f, ip, s);
}

// ==================== 页内 Flate 流预解压(堆碎片化救场) ====================

// 【作用】判断流对象的 /Filter 是否 FlateDecode(/Filter 可能是 Name, 也可能是
//         多级滤镜数组 —— 与 runOneStream 的判定口径保持一致, 只看第一个)。
// 【入参】stm —— 流对象。【返回值】bool —— true=FlateDecode 流。
static bool isFlateStream(const Obj& stm) {
  const Obj* filter = stm.find("Filter");
  if (filter == nullptr) {
    return false;
  }
  if (filter->type == ObjType::Name) {
    return filter->str == "FlateDecode";
  }
  if (filter->type == ObjType::Array && !filter->arr.empty()) {
    return filter->arr[0].type == ObjType::Name && filter->arr[0].str == "FlateDecode";
  }
  return false;
}

// 【作用】收集 node(页/Form/字体字典)可达的所有 FlateDecode 流的 (数据区偏移, 长度):
//         /Contents 内容流 + /Resources /XObject 里的 Form(递归其自带 /Resources)与
//         Flate 图像流 + /Font 的 /ToUnicode 映射流(碎片堆下 CMap 走 one-shot 会被
//         截断 → 中文映射残缺 → 文字丢块, 所以必须一并预解压)。同一流被多处引用
//         只收一次(按 streamOff 去重)。
// 【入参】impl/f —— 解析状态与文件; node —— 页/Form(Stream 或 Dict)/Resources 字典;
//         depth —— 递归深度(防 Form 引 Form 打环); out —— 收集结果。【返回值】无。
// 【作用】把 /Resources /Font 下每个字体字典的 /ToUnicode 流收进清单(【非递归】)。
//   【为什么单独拆成函数】collectFlateStreams 是递归函数: 帧里同时活着的 Obj 越多、
//   递归越深, 栈涨得越快(渲染任务栈只有几 KB)。字体这摊不递归, 拆出去能让递归主帧
//   少背 3 个 Obj(fonts / fd / tu) —— 省下的正是深递归时最缺的那部分栈。
// 【入参】impl/f —— 解析状态与文件; res —— /Resources 字典; out —— 清单(streamOff, streamLen)。
// 【返回值】无。
static void collectFontToUnicode(Pdf::Impl* impl, HalFile& f, const Obj& res,
                                 std::vector<std::pair<uint32_t, uint32_t>>& out) {
  Obj fonts;
  if (!dictGet(impl, f, res, "Font", fonts) || fonts.type != ObjType::Dict) {
    return;
  }
  for (const auto& kv : fonts.dict) {
    Obj fd;
    if (!deref(impl, f, kv.second, fd, 0) || fd.type != ObjType::Dict) {
      continue;
    }
    Obj tu;
    if (!dictGet(impl, f, fd, "ToUnicode", tu)) {
      continue;
    }
    LOG_DBG(kTag, "collect: ToUnicode off=%d len=%u flate=%s", (int)tu.streamOff,
            (unsigned)tu.streamLen, isFlateStream(tu) ? "yes" : "no");
    if (tu.type != ObjType::Stream || tu.streamOff < 0 || !isFlateStream(tu)) {
      continue;
    }
    bool seen = false;
    for (const auto& e : out) {
      if (e.first == static_cast<uint32_t>(tu.streamOff)) {
        seen = true;
        break;
      }
    }
    if (!seen) {
      out.emplace_back(static_cast<uint32_t>(tu.streamOff), tu.streamLen);
    }
  }
}

static void collectFlateStreams(Pdf::Impl* impl, HalFile& f, const Obj& node, int depth,
                                std::vector<std::pair<uint32_t, uint32_t>>& out) {
  // 深度上限 3: 真实 PDF 的 Form XObject 嵌套通常 1~2 层; 更深的既罕见又费栈
  //   (渲染任务栈只有几 KB, 递归每层都要放若干 Obj)。
  if (depth > 3 || (node.type != ObjType::Dict && node.type != ObjType::Stream)) {
    return;
  }
  auto pushIfNew = [&](const Obj& stm) {
    if (stm.type != ObjType::Stream || stm.streamOff < 0 || !isFlateStream(stm)) {
      return;
    }
    for (const auto& e : out) {
      if (e.first == static_cast<uint32_t>(stm.streamOff)) {
        return;  // 已收(同一 XObject 被引用多次)
      }
    }
    out.emplace_back(static_cast<uint32_t>(stm.streamOff), stm.streamLen);
  };
  // 1) /Contents: 单个流引用或数组(数组=多个流按序拼接成一个逻辑内容流)
  Obj contents;
  if (dictGet(impl, f, node, "Contents", contents)) {
    if (contents.type == ObjType::Array) {
      for (const Obj& e : contents.arr) {
        Obj s;
        if (deref(impl, f, e, s, 0)) {
          pushIfNew(s);
        }
      }
    } else {
      pushIfNew(contents);
    }
  }
  // 2) /Resources: XObject(Form 递归 / 图像)与 Font(/ToUnicode)
  Obj res;
  if (dictGet(impl, f, node, "Resources", res) && res.type == ObjType::Dict) {
    Obj xo;
    if (dictGet(impl, f, res, "XObject", xo) && xo.type == ObjType::Dict) {
      for (const auto& kv : xo.dict) {
        Obj x;
        if (!deref(impl, f, kv.second, x, 0) || x.type != ObjType::Stream) {
          continue;
        }
        pushIfNew(x);
        const Obj* st = x.find("Subtype");
        if (st != nullptr && st->type == ObjType::Name && st->str == "Form") {
          collectFlateStreams(impl, f, x, depth + 1, out);
        }
      }
    }
    collectFontToUnicode(impl, f, res, out);  // 独立函数帧: 不占递归帧的栈
  } else {
    LOG_DBG(kTag, "collect: no resources at depth=%d (type=%d)", depth, (int)node.type);
  }
}

// 预解压链路需要的最小剩余栈(字节)。经验值: 四层深帧 + Form 递归 1~2 层 + 中断现场,
//   Xtensa(-Os) 下实测约 2.5~3KB, 留 4KB 门槛给偶发深页(异常嵌套的 /Resources)留余量。
constexpr size_t kPreDecompressStackNeed = 4096u;

// 【作用】堆碎片化放不下 32KB 滑窗时的救场: 借帧缓冲(FrameBufferLoan, EPUB 章节构建
//         的同款机制 —— InflateStream 会把 state+32KB 滑窗都放进借出的帧缓冲, 零堆开销),
//         把本页所有 Flate 流【以及收集过程触碰过的对象流】预解压到 SD 临时文件; 解释
//         阶段 FlateSource/loadFromObjStm 直接读临时文件。
//         ⚠ 前提: 必须发生在【任何绘制之前】 —— 借出/归还都会把帧缓冲抹白
//         (renderPage 的调用方先 clearScreen, 本函数结束帧缓冲又恢复全白, 正好接上)。
// 【入参】impl —— 解析状态(cachePath 决定临时文件落在哪); renderer —— 渲染器(借出帧缓冲);
//         f —— 已打开的 PDF 文件; page —— 页字典; temps —— 出参, Flate 流的 streamOff →
//         临时文件路径; objstmTemps —— 出参, 对象流号 → 临时文件路径(整个对象流的裸解压字节)。
// 【返回值】无(单个流失败只是跳过, 该流解释时回落到堆路径 one-shot)。
static void preDecompressPageStreams(Pdf::Impl* impl, GfxRenderer& renderer, HalFile& f,
                                     const Obj& page,
                                     std::vector<std::pair<uint32_t, std::string>>& temps,
                                     std::vector<std::pair<uint32_t, std::string>>& objstmTemps) {
  // ---- 栈守卫(2026-09-07 实机崩溃后加) ----
  //   【事故】本函数一进来就在 ActivityManagerRender 任务(栈 6144B)上叠了
  //   collect → deref → getObjByNum → parseIndirectObject → parseValue 四层深帧,
  //   实测把 6KB 栈打穿 → Backtrace |<-CORRUPTED + panic 原因行丢失 + 重启。
  //   【对策】进来先量栈: 不够就【整体放弃预解压】(退化成旧的堆路径, 顶多这一页渲染差,
  //   但绝不崩)。宁可少救一页, 不可整机重启。
  const size_t stackFree = freeStackBytes();
  if (stackFree < kPreDecompressStackNeed) {
    LOG_INF(kTag, "pre-decompress skipped: stack tight (free=%u need>=%u)",
            static_cast<unsigned>(stackFree), static_cast<unsigned>(kPreDecompressStackNeed));
    return;
  }
  if (!renderer.hasFrameBuffer()) {
    return;  // 帧缓冲本就不可借(异常状态/已被借走): 不勉强
  }
  GfxRenderer::FrameBufferLoan loan(renderer);
  if (renderer.hasFrameBuffer()) {
    return;  // 借出没生效(嵌套保护触发): 放弃
  }
  Storage.mkdir(impl->cachePath.c_str(), true);  // 临时文件落在页缓存目录里
  // ---- ①+③ 收敛循环: 走对象图收集 Flate 流 → 导出新触碰的对象流 → 再走一遍 ----
  //   【为什么要循环(鸡生蛋问题)】收集走图本身要解对象流: 第一轮若堆缓冲把
  //   大对象流截断(碎片堆下 largest-16KB 上限), /Resources 取不到 → 收不到
  //   XObject/ToUnicode; 把对象流导出成 SD 临时文件后再走一轮, 才能把图走全。
  //   实测 1~2 轮收敛, 上限 3 轮防病态结构死循环。
  //   【为什么对象流先于 Flate 流导出】Flate 流清单是"最后一轮收集"的产物,
  //   必须等对象流收敛后再导, 否则收的就是残缺清单。
  std::vector<std::pair<uint32_t, uint32_t>> streams;
  uint32_t nObjStms = 0;
  impl->touchedObjStms.clear();
  g_objStmTemps = &objstmTemps;  // 收集过程中新导出的对象流立即生效(本轮后续即可从 SD 切片)
  for (int round = 0; round < 3; ++round) {
    streams.clear();
    g_recordObjStms = true;
    collectFlateStreams(impl, f, page, 0, streams);
    g_recordObjStms = false;
    // 触碰过、且尚未导出过的对象流 → 整个解压落 SD
    //   【为什么】碎片堆下堆缓冲被 largest-16KB 截断(实测 p4 的 45KB 对象流只装下
    //   14.3KB), 落在尾部的对象(常是 /Resources /Font)取不到 → 字体退化/丢字。
    bool added = false;
    for (const uint32_t onum : impl->touchedObjStms) {
      bool exported = false;
      for (const auto& kv : objstmTemps) {
        if (kv.first == onum) {
          exported = true;
          break;
        }
      }
      if (exported) {
        continue;
      }
      const auto* e = impl->findXref(onum);
      if (e == nullptr || e->inStream()) {
        continue;  // 对象流本身应是普通对象(type 1)
      }
      Obj stm;
      if (!parseIndirectObject(impl, f, static_cast<int64_t>(e->off()), stm) ||
          stm.type != ObjType::Stream) {
        continue;
      }
      FlateSource src(&f, stm.streamOff, stm.streamLen);
      if (!src.init()) {
        continue;
      }
      const std::string dst = impl->cachePath + "/o" + std::to_string(onum);
      HalFile out;
      if (!Storage.openFileForWrite(kTag, dst, out)) {
        continue;
      }
      bool ok = true;
      uint32_t bytes = 0;
      uint8_t buf[512];
      for (;;) {
        const int got = src.read(buf, static_cast<int>(sizeof(buf)));
        if (got <= 0) {
          break;
        }
        if (out.write(buf, static_cast<size_t>(got)) != static_cast<size_t>(got)) {
          ok = false;  // SD 写失败(卡满?): 别留半个文件
          break;
        }
        bytes += static_cast<uint32_t>(got);
      }
      out.close();
      // 0 字节 = 解压没产出(流损坏/解压器没初始化对): 视同失败。
      //   【为什么不能容忍空文件】解释阶段 tier-0 查表会优先命中空临时文件,
      //   读到 EOF 直接返回空 → 把堆路径的降级机会也掩盖掉(实机教训)。
      if (ok && bytes == 0 && stm.streamLen > 0) {
        LOG_INF(kTag, "pre-decompress: objstm %u produced 0 bytes (len=%u), discard",
                static_cast<unsigned>(onum), static_cast<unsigned>(stm.streamLen));
        ok = false;
      }
      if (ok) {
        objstmTemps.emplace_back(onum, dst);
        ++nObjStms;
        added = true;
      } else {
        Storage.remove(dst.c_str());
      }
    }
    if (!added) {
      break;  // 本轮没有新导出的对象流 → 对象图已走全, 收敛
    }
    LOG_DBG(kTag, "pre-decompress round %d: +%u objstms, re-collect", round,
            static_cast<unsigned>(objstmTemps.size()));
  }
  // ---- ② Flate 流逐个解压落 SD(借出的帧缓冲供 InflateStream 零堆使用) ----
  uint32_t outBytes = 0;
  uint32_t nStreams = 0;
  for (const auto& s : streams) {
    FlateSource src(&f, static_cast<int64_t>(s.first), s.second);
    if (!src.init()) {
      continue;  // 帧缓冲借用期间流式 init 正常应成功; 失败的流解释时回落堆路径
    }
    const std::string dst = impl->cachePath + "/t" + std::to_string(s.first);
    HalFile out;
    if (!Storage.openFileForWrite(kTag, dst, out)) {
      continue;
    }
    bool ok = true;
    uint32_t bytes = 0;
    uint8_t buf[512];
    for (;;) {
      const int got = src.read(buf, static_cast<int>(sizeof(buf)));
      if (got <= 0) {
        break;
      }
      if (out.write(buf, static_cast<size_t>(got)) != static_cast<size_t>(got)) {
        ok = false;  // SD 写失败(卡满?): 别留半个文件
        break;
      }
      bytes += static_cast<uint32_t>(got);
    }
    out.close();
    // 0 字节 = 解压没产出: 视同失败丢弃(空临时文件会在解释阶段被 tier-0 优先
    //   命中, 把堆路径降级机会也掩盖掉 —— 实机 2026-09-07 零算子事故的直接机制)。
    if (ok && bytes == 0 && s.second > 0) {
      LOG_INF(kTag, "pre-decompress: stream off=%u produced 0 bytes (len=%u), discard",
              static_cast<unsigned>(s.first), static_cast<unsigned>(s.second));
      ok = false;
    }
    if (ok) {
      temps.emplace_back(s.first, dst);
      ++nStreams;
      outBytes += bytes;
    } else {
      Storage.remove(dst.c_str());
    }
  }
  g_flateTemps = &temps;
  LOG_INF(kTag, "pre-decompress: %u/%u flate streams (%u bytes) + %u objstms -> SD (fb loan)",
          static_cast<unsigned>(nStreams), static_cast<unsigned>(streams.size()),
          static_cast<unsigned>(outBytes), static_cast<unsigned>(nObjStms));
  // loan 析构: 帧缓冲恢复全白(此刻还没画任何东西, 白正是绘制前的状态)
}

}  // namespace

// =====================================================================
// 10. xref 损坏时的兜底: 全文件扫描重建
// =====================================================================

namespace {

// 【作用】startxref / xref 全损坏时, 直接扫文件文本重建索引。
//   【为什么值得做】现实里被"微信/邮件转存""分段下载"弄坏的 PDF 极常见: 尾部的 startxref
//   偏移对不上, 但对象本身完好。全文件扫 "N 0 obj" 就能还原 xref; 再扫 "/Root N 0 R"
//   就能拿到目录根。这比直接报"打不开"友好得多。
//   【代价】是 O(文件长度) 的整文件读, 但只在正常路径失败后才走, 且 4KB 分块不进堆。
// 【入参】impl —— 解析状态(会往 xref / rootObj 里填); f —— 已打开文件。
// 【返回值】bool —— true=至少重建出了 /Root 与若干对象。
bool rebuildByScan(Pdf::Impl* impl, HalFile& f) {
  const size_t fs = f.size();
  if (fs == 0) {
    return false;
  }
  constexpr size_t kChunk = 4096;
  std::string carry;  // 保留上一块尾部, 保证跨块边界的 "12 0 obj" / "/Root 5 0 R" 也能命中
  std::string block;
  uint32_t lastRoot = 0;
  size_t xrefCount = 0;

  for (size_t off = 0; off < fs; off += kChunk) {
    // 每 32 块(128KB)喂一次看门狗: 本函数是全文件扫描, 大 PDF 上远超 TWDT 的 5s,
    // 而调用者(Activity::onEnter → loadPdf)在 loopTask 上被同步阻塞、无法自行喂狗。
    // 详见 feedWatchdog() 注释。
    if (((off / kChunk) & 31u) == 0) {
      feedWatchdog();
    }
    size_t want = fs - off;
    if (want > kChunk) {
      want = kChunk;
    }
    block.resize(want);
    if (!f.seek(off)) {
      break;
    }
    const int got = f.read(&block[0], want);
    if (got <= 0) {
      break;
    }
    block.resize(static_cast<size_t>(got));
    const std::string s = carry + block;

    // (a) 扫 "N 0 obj" —— 建立对象号 → 文件偏移
    size_t p = 0;
    for (;;) {
      const size_t q = s.find(" 0 obj", p);
      if (q == std::string::npos) {
        break;
      }
      size_t ds = q;
      while (ds > 0 && s[ds - 1] >= '0' && s[ds - 1] <= '9') {
        --ds;
      }
      if (ds < q) {
        const uint32_t num = static_cast<uint32_t>(strtoul(s.c_str() + ds, nullptr, 10));
        const int64_t absOff = static_cast<int64_t>(off) - static_cast<int64_t>(carry.size()) +
                               static_cast<int64_t>(ds);
        if (absOff >= 0) {
          if (pushXrefFile(impl, num, static_cast<uint32_t>(absOff))) {
            ++xrefCount;
          }
        }
      }
      p = q + 6;
    }

    // (b) 扫 "/Root N 0 R" —— 取最后一个(增量更新里最后写的才是最新的)
    size_t r = 0;
    for (;;) {
      r = s.find("/Root", r);
      if (r == std::string::npos) {
        break;
      }
      size_t q2 = r + 5;
      while (q2 < s.size() && (s[q2] == ' ' || s[q2] == '\r' || s[q2] == '\n' || s[q2] == '\t')) {
        ++q2;
      }
      char* endp = nullptr;
      const unsigned long n = strtoul(s.c_str() + q2, &endp, 10);
      if (endp != nullptr && endp != s.c_str() + q2 && strncmp(endp, " 0 R", 4) == 0) {
        lastRoot = static_cast<uint32_t>(n);
      }
      r += 5;
    }

    carry = s.substr(s.size() > 32 ? s.size() - 32 : 0);
  }

  if (lastRoot != 0) {
    impl->rootObj = lastRoot;
  }
  LOG_INF(kTag, "rebuild by scan: %u objects, root=%u", static_cast<unsigned>(xrefCount),
          static_cast<unsigned>(impl->rootObj));
  return (impl->rootObj != 0) && (xrefCount > 0);
}

// 【作用】xref 表按对象号排序并去重(二分查找的前提)。
//   【为什么去重要保留"最先出现的"】xref 链是从新到旧遍历的(Prev 指向增量更新的上一节),
//   所以先灌进来的条目就是最新版本, 后面同号的旧条目必须丢弃。
// 【入参】impl —— 解析状态。【返回值】无。
void sortAndDedupXref(Pdf::Impl* impl) {
  // 手写插入排序: 避免为此引入 <algorithm>(std::sort 会实例化出相当可观的模板代码)。
  //   xref 条目数一般是 10^2 ~ 10^4 量级, O(n^2) 在最坏情况(1 万条)是 1 亿次比较 —— 太慢。
  //   故这里改用"先排序再去重"的两趟法: 排序用 shell 排序(无额外内存、代码量小)。
  auto& v = impl->xref;
  const size_t n = v.size();
  for (size_t gap = n / 2; gap > 0; gap /= 2) {
    for (size_t i = gap; i < n; ++i) {
      Pdf::Impl::XrefEnt tmp = v[i];
      size_t j = i;
      while (j >= gap && v[j - gap].num > tmp.num) {
        v[j] = v[j - gap];
        j -= gap;
      }
      v[j] = tmp;
    }
  }
  size_t w = 0;
  for (size_t i = 0; i < n; ++i) {
    if (w == 0 || v[w - 1].num != v[i].num) {
      v[w++] = v[i];
    }
  }
  v.resize(w);
}

// 【作用】看某个偏移处的开头 4 个字节(用来判断是经典 xref 表还是 xref 流)。
// 【入参】f —— 文件; off —— 偏移; out —— 出参缓冲(至少 5 字节)。
// 【返回值】bool —— true=读到。
bool peekHead(HalFile& f, int64_t off, char* out) {
  memset(out, 0, 5);
  if (off < 0 || !f.seek(static_cast<size_t>(off))) {
    return false;
  }
  uint8_t b[4];
  const int got = f.read(b, sizeof(b));
  if (got <= 0) {
    return false;
  }
  memcpy(out, b, static_cast<size_t>(got));
  return true;
}

}  // namespace

// =====================================================================
// 11. Pdf 公共接口实现
// =====================================================================

Pdf::Pdf(std::string path, const std::string& cacheDir) : impl_(makeUniqueNoThrow<Pdf::Impl>()) {
  if (impl_ == nullptr) {
    return;  // 内存不足: 保持 impl_ 为空, load() 会失败并给出错误
  }
  impl_->path = std::move(path);
  impl_->cacheDir = cacheDir;
  // 缓存目录名: pdf_<路径哈希> —— 与项目里 epub_/txt_/xtc_ 前缀同约定, 保证不同书互不干扰。
  impl_->cachePath = cacheDir + "/pdf_" + std::to_string(std::hash<std::string>{}(impl_->path));
}

Pdf::~Pdf() = default;

bool Pdf::load() {
  if (impl_ == nullptr) {
    return false;
  }
  impl_->loaded = false;
  impl_->lastError = nullptr;
  impl_->xref.clear();
  impl_->pageObjNums.clear();
  impl_->rootObj = 0;
  impl_->objStmNum = 0xFFFFFFFFu;
  // 释放上一本书的对象流缓冲: 64KB 不是小数目, 重新 load 时必须先还回去。
  impl_->objStmBuf.reset();
  impl_->objStmBufLen = 0;

  HalFile f;
  if (!impl_->openFile(f)) {
    impl_->lastError = "Cannot open PDF file";
    return false;
  }

  // ---- 1) 沿 /Prev 链解析 xref(经典表或 xref 流) ----
  int64_t xrefOff = findStartXref(f);
  Obj trailer;
  bool haveTrailer = false;
  for (int hop = 0; hop < 16 && xrefOff > 0; ++hop) {
    char head[5] = {0};
    if (!peekHead(f, xrefOff, head)) {
      LOG_DBG(kTag, "xref: cannot peek at %ld", (long)xrefOff);
      break;
    }
    LOG_DBG(kTag, "xref: hop=%d off=%ld head='%s'", hop, (long)xrefOff, head);
    uint32_t prev = 0;
    Obj tr;
    bool ok = false;
    if (strncmp(head, "xref", 4) == 0) {
      // 作用: parseXrefClassic —— 解析 "xref / N M / 0000000000 65535 f ..." 形式的经典表。
      ok = parseXrefClassic(impl_.get(), f, xrefOff, tr, prev);
    } else {
      // 开头不是 "xref" 而是数字 → 这是一个 xref【流】对象(PDF 1.5+), 形如 "1821 0 obj"。
      //   xrefOff 本身就是该对象的绝对偏移, 直接交给 parseXrefStream(不能先查 xref 表)。
      const uint32_t objNum = static_cast<uint32_t>(strtoul(head, nullptr, 10));
      ok = (objNum > 0) && parseXrefStream(impl_.get(), f, xrefOff, tr, prev);
    }
    if (!ok) {
      break;
    }
    if (!haveTrailer) {
      trailer = tr;  // 第一份(最新)trailer 才带最终的 /Root 与 /Info
      haveTrailer = true;
    }
    if (prev == 0) {
      break;
    }
    xrefOff = static_cast<int64_t>(prev);
  }

  // ---- 2) 从 trailer 拿 /Root ----
  //   ⚠️ 这里【不能】用 dictGet(): dictGet 会自动解引用, 返回的会是目录【字典】而不是引用,
  //   于是 `rootRef.type == Ref` 永远不成立 → rootObj 永远是 0 → 每本书都掉进扫描兜底。
  //   而且解引用还要求 xref 已建好(对象可能在对象流里), 这是不必要的依赖。直接读原始值即可。
  if (haveTrailer) {
    const Obj* rv = trailer.find("Root");
    if (rv != nullptr && rv->type == ObjType::Ref) {
      impl_->rootObj = rv->refNum;
    }
  }

  // ---- 2.5) 按 trailer 的 /Size 一次性把 xref 容量开足 ----
  //   【为什么必须放在全扫描兜底之前】下面的 rebuildByScan 会 clear() 后重新灌条目, 而 clear()
  //   不释放 capacity —— 容量若仍是 1024, 灌到 1280 就又撞上翻倍扩容的 48KB 峰值, 结果和上一轮
  //   一样截断在 1280 条, 整遍全文件扫描白跑, root=1740 依旧进不了表。先按 /Size 开好容量,
  //   扫描出来的条目才真正装得下(详见 reserveXref 注释)。
  if (haveTrailer) {
    const double sz = dictNum(impl_.get(), f, trailer, "Size", 0);
    if (sz > 0) {
      const size_t capBefore = impl_->xref.capacity();
      const bool got = reserveXref(impl_.get(), static_cast<size_t>(sz));
      // 这条日志直接反映本次修复是否生效: cap 若能一次开到 /Size(如 1024 -> 1740),
      //   后续就不会再出现 "xref limit reached (1280 entries)" 和全文件扫描。
      LOG_DBG(kTag, "xref reserve: /Size=%u cap %u -> %u (%s)", static_cast<unsigned>(sz),
              static_cast<unsigned>(capBefore), static_cast<unsigned>(impl_->xref.capacity()),
              got ? "ok" : "heap tight");
    }
  }

  // ---- 3) xref 太破 → 全文件扫描兜底 ----
  //   触发条件新增: 已知 /Root 却不在(被堆上限截断的) xref 里 —— 这种情况不能漏掉全扫描补全,
  //   否则会像 M.pdf 那样直接报 "Cannot read PDF catalog"。
  if (impl_->rootObj == 0 || impl_->xref.size() < 2 ||
      impl_->findXref(impl_->rootObj) == nullptr) {
    if (impl_->rootObj == 0) {
      // 连 /Root 都不知道: 必须靠扫描重建索引, 失败才真正致命。
      LOG_INF(kTag, "xref unusable (root=%u, entries=%u), falling back to full scan",
              static_cast<unsigned>(impl_->rootObj), static_cast<unsigned>(impl_->xref.size()));
      impl_->xref.clear();
      if (!rebuildByScan(impl_.get(), f)) {
        impl_->lastError = "PDF index is damaged";
        return false;
      }
    } else {
      // /Root 已知但不在 xref 里(被堆上限截断): 扫描补全更多对象; 失败也不致命 ——
      // 因为下面的 getObjByNum 会按需全文件定位该对象(见 locateObjByScan)。
      LOG_INF(kTag, "root %u missing from truncated xref (entries=%u), trying full scan",
              static_cast<unsigned>(impl_->rootObj), static_cast<unsigned>(impl_->xref.size()));
      impl_->xref.clear();
      rebuildByScan(impl_.get(), f);  // 忽略返回值: 成功补全更多对象, 失败则交给 on-demand 兜底
    }
  }
  sortAndDedupXref(impl_.get());

  // ---- 4) 走页树 ----
  {
    const auto* e = impl_->findXref(impl_->rootObj);
    // 注意: type=1(文件对象)时 objStm/idx 是打包位里的无意义值, 只在 type=2 时打印。
    LOG_DBG(kTag, "catalog: root=%u xref=%u entry=%s type=%d off=%u",
            static_cast<unsigned>(impl_->rootObj), static_cast<unsigned>(impl_->xref.size()),
            e ? "yes" : "NO", e ? (e->inStream() ? 2 : 1) : -1, e ? (unsigned)e->off() : 0u);
  }
  Obj root;
  if (!getObjByNum(impl_.get(), f, impl_->rootObj, root) || root.type != ObjType::Dict) {
    impl_->lastError = "Cannot read PDF catalog";
    return false;
  }
  Obj pages;
  if (!dictGet(impl_.get(), f, root, "Pages", pages)) {
    impl_->lastError = "PDF catalog has no /Pages";
    return false;
  }
  if (!walkPageTree(impl_.get(), f, pages, 0) || impl_->pageObjNums.empty()) {
    impl_->lastError = "Cannot read PDF page tree";
    return false;
  }

  // ---- 5) 文档信息(可选) ----
  Obj infoRef;
  if (haveTrailer && dictGet(impl_.get(), f, trailer, "Info", infoRef)) {
    readInfo(impl_.get(), f, infoRef);
  }

  impl_->loaded = true;
  // [2026-09-09] 打开文档【立即】做一次缓存目录代次校验(见 setupCacheDir 注释)。
  //   【为什么必须在这里】代次校验不能只挂在 savePageBmp 里: 页缓存一旦命中, renderPage 走快路径
  //   直接 memcpy 并 return, 根本不会调用 savePageBmp → 旧代次坏图永远命中, 代次机制形同虚设。
  //   挂在 load() 则"打开书"这一刻就完成作废, 之后 isPageCached() 自然全 false, 全部重新解码。
  setupCacheDir();
  LOG_INF(kTag, "loaded %u pages, %u xref entries", static_cast<unsigned>(impl_->pageObjNums.size()),
          static_cast<unsigned>(impl_->xref.size()));
  return true;
}

bool Pdf::isLoaded() const { return (impl_ != nullptr) && impl_->loaded; }

// [2026-09-10] 包装 Impl::scanFirstPageForProgressive, 缓存结果到 progressiveImageCount_ 供后续查询。
//   调用一次即可; 重复调用每次都重扫(约 5ms 不重复算账, 不缓存)。返回 0 = 全部 baseline; >0 = N 张 progressive。
int Pdf::scanAndCountProgressiveImages() {
  if (impl_ == nullptr) {
    return -1;
  }
  const int n = impl_->scanFirstPageForProgressive();
  impl_->progressiveImageCount_ = (n < 0) ? 0 : n;
  return n;
}

// [2026-09-09] 页缓存【代次】: 渲染逻辑/参数发生"宽高不变但画面变了"的改动时, 把这里 +1。
//   旧代次的 BMP 尺寸校验(见 drawPageBmp)照样通过, 会被长期误命中, 必须靠代次整体作废。
//   当前 =2 的原因: 代次 1 时期留下的页缓存里有大量"堆不足 → 内容流没解开 → 只剩左上角一小块"
//   的降级坏图(实机现象), 宽高完全相同所以永远命中, 只能整批作废。
static constexpr uint32_t kCacheGen = 2;

bool Pdf::lastPageDegraded() const {
  return (impl_ != nullptr) && impl_->lastPageDegraded;
}

void Pdf::setupCacheDir() const {
  if (impl_ == nullptr) {
    return;
  }
  // ---- [2026-09-09] 代次校验: 缓存目录里记一个 gen.txt, 代次不符就整目录作废重建 ----
  // 【为什么不用"文件名/目录名加后缀"】那样旧目录会变孤儿, 永远占着 SD 空间(每本十几 MB)。
  //   写在目录【内部】则新旧共用同一个 cachePath: 作废时直接 removeDir, 不留孤儿;
  //   且 clearCache()/删书逻辑完全不受影响(它们只看 cachePath)。
  // 【代价】打开 PDF 时多一次几字节的读写, 可忽略; 代次变迁只发生一次。
  const std::string genPath = impl_->cachePath + "/gen.txt";
  bool genOk = false;
  {
    HalFile in;
    if (Storage.openFileForRead(kTag, genPath.c_str(), in)) {
      char buf[16] = {0};
      const int n = in.read(buf, static_cast<int>(sizeof(buf)) - 1);
      in.close();
      // 作用: atoi(str) -> int —— 把十进制字符串转整数(失败返回 0, 与 kCacheGen 不同即可作废)。
      if (n > 0 && static_cast<uint32_t>(atoi(buf)) == kCacheGen) {
        genOk = true;
      }
    }
  }
  if (!genOk) {
    if (Storage.exists(impl_->cachePath.c_str())) {
      LOG_INF(kTag, "page cache gen mismatch -> purging %s", impl_->cachePath.c_str());
      // 作用: Storage.removeDir(path) -> bool —— 递归删目录; 目录不存在时无害。
      Storage.removeDir(impl_->cachePath.c_str());
    }
    // 作用: Storage.mkdir(path, pFlag=true) —— 递归建目录, 已存在时也不报错。
    Storage.mkdir(impl_->cachePath.c_str(), true);
    HalFile out;
    if (Storage.openFileForWrite(kTag, genPath.c_str(), out)) {
      char buf[16] = {0};
      snprintf(buf, sizeof(buf), "%u", static_cast<unsigned>(kCacheGen));
      out.write(buf, strlen(buf));
      out.flush();
      out.close();  // 必须先关再判: 未 flush/关闭的内容可能还在缓冲里
    }
    return;
  }
  Storage.mkdir(impl_->cachePath.c_str(), true);
}

bool Pdf::clearCache() const {
  if (impl_ == nullptr) {
    return false;
  }
  if (!Storage.exists(impl_->cachePath.c_str())) {
    return true;  // 本来就没缓存: 视为成功(幂等)
  }
  // 作用: Storage.removeDir(path) —— 递归删除目录及其内容。
  return Storage.removeDir(impl_->cachePath.c_str());
}

const std::string& Pdf::getPath() const {
  static const std::string kEmpty;
  return (impl_ == nullptr) ? kEmpty : impl_->path;
}

const std::string& Pdf::getCachePath() const {
  static const std::string kEmpty;
  return (impl_ == nullptr) ? kEmpty : impl_->cachePath;
}

std::string Pdf::getTitle() const {
  if (impl_ == nullptr) {
    return std::string();
  }
  if (!impl_->title.empty()) {
    return impl_->title;
  }
  // 回退: 取文件名去扩展名(形如 "/books/foo.pdf" → "foo")
  const size_t slash = impl_->path.find_last_of('/');
  std::string name = (slash == std::string::npos) ? impl_->path : impl_->path.substr(slash + 1);
  const size_t dot = name.find_last_of('.');
  if (dot != std::string::npos) {
    name = name.substr(0, dot);
  }
  return name;
}

std::string Pdf::getAuthor() const {
  if (impl_ == nullptr) {
    return std::string();
  }
  return impl_->author;
}

uint32_t Pdf::getPageCount() const {
  return (impl_ == nullptr) ? 0 : static_cast<uint32_t>(impl_->pageObjNums.size());
}

uint8_t Pdf::calculateProgress(uint32_t pageIndex) const {
  const uint32_t n = getPageCount();
  if (n == 0) {
    return 0;
  }
  uint32_t p = ((pageIndex + 1) * 100) / n;
  if (p < 1) {
    p = 1;  // 与 Xtc::calculateProgress 同语义: 至少 1%
  }
  if (p > 100) {
    p = 100;
  }
  return static_cast<uint8_t>(p);
}

std::string Pdf::getPageBmpPath(uint32_t index) const {
  if (impl_ == nullptr) {
    return std::string();
  }
  char name[24];
  snprintf(name, sizeof(name), "page_%u.bmp", static_cast<unsigned>(index));
  return impl_->cachePath + "/" + name;
}

bool Pdf::isPageCached(uint32_t index) const {
  if (impl_ == nullptr) {
    return false;
  }
  return Storage.exists(getPageBmpPath(index).c_str());
}

// [2026-09-09] 落页缓存的 SD 剩余空间下限: 剩余空间低于此值时【先清掉本书旧页缓存, 再写新页】。
//   20MB 的依据: 一页 1bpp BMP ≈ 54KB, 20MB ≈ 370 页的余量; 卡真到这个水位时,
//   必须让位给固件下载、阅读进度 recent.json、EPUB 解析产物这些同样要写 SD 的功能。
//   注: 本项目没有 LRU/孤儿回收, 该阈值是唯一的空间护栏(详见 savePageBmp 内注释)。
static constexpr uint64_t kMinFreeBytesForCache = 20ULL * 1024ULL * 1024ULL;

bool Pdf::savePageBmp(uint32_t index, const uint8_t* framebuffer, int width, int height) const {
  if (impl_ == nullptr || framebuffer == nullptr || width <= 0 || height <= 0) {
    return false;
  }

  // ---- [2026-09-09] 写前空间兜底: 剩余不足 → 先清本书旧缓存, 再写新页 ----
  // 【为什么需要】页缓存是"顺手写"的(每页 ~54KB, 一本几百页就是十几 MB), 此前完全不查剩余
  //   空间: 卡快满时强写要么写一半失败(下面已有 remove 清理半截文件), 要么把仅剩空间吃干。
  // 【策略: 以新为主】判定哪些旧页该留要做 LRU, 成本高且没必要 —— 旧页随时能重新解码,
  //   于是空间一告急就把本书的页缓存整目录删光, 保证"当前正在看的页"优先拿到空间。
  // 【为什么放这里】必须在 malloc / setupCacheDir / 开文件【之前】: 删除与后续写同一目录,
  //   顺序颠倒就会把刚删完又建好的目录搞乱; 且此时返回/清理都不留半截文件。
  // 【为什么用 sdTotalBytes/sdUsedBytes】两者都是 O(1) 缓存读(used 有 20s TTL, 见 SDCardManager
  //   头文件注释), 不会像 freeClusterCount 那样扫 FAT —— 本函数在翻页路径上, 不能引入卡顿。
  //   TTL 带来的"删完仍读到旧值"问题由下面的宽限窗解决。
#if defined(PDF_HAS_SD_SPACE_API)
  {
    // 【宽限窗】刚清过旧缓存后的 20s 内【不再检查、直接放行写新页】。
    //   原因: SdMan.sdUsedBytes() 内部有 20s TTL 缓存(见 SDCardManager.cpp:329), 删除刚完成后
    //   再读仍然是删除前的旧值 → 复判必然"仍不足" → 会把刚写进去的新页又删掉, 陷入
    //   "写 1 页 → 立刻删掉"的死循环。故窗口内信任"刚腾出的空间", 让新页优先落盘;
    //   20s 后 TTL 过期, 下一次落缓存会拿到真实用量重新判定。
    static uint32_t s_cacheClearedAtMs = 0;
    constexpr uint32_t kUsedBytesTtlMs = 20000;  // 与 SDCardManager::USED_BYTES_CACHE_TTL_MS 对齐
    const uint32_t nowMs = millis();
    const bool inGraceWindow =
        (s_cacheClearedAtMs != 0) && ((nowMs - s_cacheClearedAtMs) < kUsedBytesTtlMs);
    if (!inGraceWindow) {
      const uint64_t totalB = SdMan.sdTotalBytes();  // 0 = 未挂载
      const uint64_t usedB = SdMan.sdUsedBytes();    // 0 = 未挂载或不可判定
      // 阈值对小卡自适应: 取 min(20MB, 总容量 5%)。400MB 以上的卡走 20MB 绝对值;
      //   256MB 这类小卡(20MB 会占 8%)退化为 5% ≈ 12.8MB, 不至于把缓存一刀切死。
      const uint64_t limitB = (totalB / 20ULL < kMinFreeBytesForCache) ? (totalB / 20ULL)
                                                                       : kMinFreeBytesForCache;
      // totalB > usedB 同时排除"未挂载"(两者皆 0)与"数据异常"(used > total)两种不该拦截的情况。
      if (totalB > usedB && (totalB - usedB) < limitB) {
        LOG_ERR(kTag,
                "savePageBmp %u: low SD space free=%lluMB < %lluMB (total=%lluMB used=%lluMB) "
                "-> clearing old page cache",
                static_cast<unsigned>(index),
                static_cast<unsigned long long>((totalB - usedB) / (1024ULL * 1024ULL)),
                static_cast<unsigned long long>(limitB / (1024ULL * 1024ULL)),
                static_cast<unsigned long long>(totalB / (1024ULL * 1024ULL)),
                static_cast<unsigned long long>(usedB / (1024ULL * 1024ULL)));
        // 【以新为主】空间不够就先腾: 删掉本书已落盘的旧页缓存(整目录, 只影响当前这一本,
        //   不影响别的书, 也不动书籍源文件)。判断不清哪些页该留 → 干脆全删, 反正旧页随时能重解。
        //   作用: clearCache() -> bool: Storage.removeDir(cachePath); 目录不存在时返回 true(幂等)。
        const bool cleared = clearCache();
        s_cacheClearedAtMs = nowMs;  // 无论删没删成都进宽限窗: 避免这一秒内反复做删除尝试
        LOG_ERR(kTag, "savePageBmp %u: clearCache=%d dir=%s", static_cast<unsigned>(index),
                static_cast<int>(cleared), impl_->cachePath.c_str());
        // 注意: 这里【不 return】, 继续往下写新页 —— 腾出的空间正是给这一页用的。
      }
    }
  }
#endif
  const uint32_t srcRow = static_cast<uint32_t>(width) / 8u;  // 1bpp: 每屏行 69 字节(552 宽)
  if (srcRow == 0) {
    return false;
  }
  const uint32_t rowPadded = (static_cast<uint32_t>(width) + 31u) / 32u * 4u;  // BMP 行必须 4 字节对齐
  uint8_t* row = static_cast<uint8_t*>(malloc(rowPadded));
  if (row == nullptr) {
    return false;
  }

  setupCacheDir();
  const std::string path = getPageBmpPath(index);
  HalFile out;
  if (!Storage.openFileForWrite(kTag, path, out)) {
    free(row);
    return false;
  }
  BmpHeader hdr;
  createBmpHeader(&hdr, width, height, BmpRowOrder::BottomUp);
  bool ok = (out.write(&hdr, sizeof(hdr)) == sizeof(hdr));
  for (int y = 0; ok && y < height; ++y) {
    memset(row, 0, rowPadded);
    // BMP 自下而上: 文件第 y 行 = 屏幕第 (height-1-y) 行
    memcpy(row, framebuffer + static_cast<size_t>(height - 1 - y) * srcRow, srcRow);
    if (out.write(row, rowPadded) != rowPadded) {
      ok = false;
    }
  }
  out.flush();
  out.close();  // 必须先关再删: 未关闭的句柄会让 remove 失败
  free(row);
  if (!ok) {
    Storage.remove(path.c_str());
    LOG_ERR(kTag, "savePageBmp %u failed", static_cast<unsigned>(index));
  }
  return ok;
}

bool Pdf::drawPageBmp(GfxRenderer& renderer, uint32_t index, int width, int height) const {
  if (impl_ == nullptr || width <= 0 || height <= 0) {
    return false;
  }
  const std::string path = getPageBmpPath(index);
  HalFile in;
  if (!Storage.openFileForRead(kTag, path, in)) {
    return false;
  }
  BmpHeader hdr;
  if (in.read(&hdr, sizeof(hdr)) != static_cast<int>(sizeof(hdr))) {
    in.close();
    return false;
  }
  // 尺寸/朝向校验: 屏幕旋转过或换了面板后旧缓存就不能直接铺, 否则会画花。
  if (hdr.infoHeader.biWidth != width || hdr.infoHeader.biHeight != height ||
      hdr.infoHeader.biBitCount != 1) {
    in.close();
    return false;
  }
  const uint32_t srcRow = static_cast<uint32_t>(width) / 8u;
  const uint32_t rowPadded = (static_cast<uint32_t>(width) + 31u) / 32u * 4u;
  uint8_t* row = static_cast<uint8_t*>(malloc(rowPadded));
  if (row == nullptr) {
    in.close();
    return false;
  }
  uint8_t* fb = renderer.getWriteTarget();
  bool ok = (fb != nullptr);
  for (int y = 0; ok && y < height; ++y) {
    int got = 0;
    while (got < static_cast<int>(rowPadded)) {
      const int n = in.read(row + got, static_cast<size_t>(rowPadded - got));
      if (n <= 0) {
        break;
      }
      got += n;
    }
    if (got != static_cast<int>(rowPadded)) {
      ok = false;
      break;
    }
    memcpy(fb + static_cast<size_t>(height - 1 - y) * srcRow, row, srcRow);
  }
  free(row);
  in.close();
  return ok;
}

bool Pdf::renderPage(GfxRenderer& renderer, uint32_t index, int canvasW, int canvasH,
                     PdfFontPicker picker) const {
  if (impl_ == nullptr || !impl_->loaded || index >= impl_->pageObjNums.size()) {
    return false;
  }
  if (canvasW <= 0 || canvasH <= 0) {
    return false;
  }

  // [2026-09-09] 每页渲染前清掉"降级渲染"标记(由 runOneStream 在内容流解压失败时置位)。
  //   必须在这里清: 标记是 per-page 的, 上一页降级不能连坐下一页。
  impl_->lastPageDegraded = false;

  // [2026-09-09] 原在此调用 uxTaskResetStackHighWaterMark() 重置栈高水位, 但本工程 FreeRTOS-Kernel 未提供该函数
  //   (仅 uxTaskGetStackHighWaterMark), 且其"历史最小剩余栈只降不升"的特性本就无 API 可重置。
  //   改为彻底移除 freeStackBytes() 字节守卫(见 kMaxDepth 上方注释), 递归保护统一由 depth 守卫承担,
  //   从根本上消除"深页渲染后所有页误判栈不足"的永久失败。

  // [2026-09-07] JPEG 解码对象池: 在 renderPage 最前、堆最整时一次性分配 JPEGDEC(~17.6KB 内联缓冲)。
  //   此设备无 PSRAM、DRAM 仅 ~300KB, 渲染中堆会碎片化(largest 从 ~31KB 掉到 <17KB),
  //   若每页 drawImage 现 new 则必然 new 不出 → JPEG 页全白。复用同一个对象(impl_ 持有)即可避开该峰值。
  //   每页都尝试补池: 首屏(堆最整)通常能成; 一旦成功即跨页复用, 此后不再 new。
  if (!impl_->jpegPool_) {
    impl_->jpegPool_ = makeUniqueNoThrow<JPEGDEC>();
    if (!impl_->jpegPool_) {
      LOG_INF(kTag, "renderPage %u: jpeg pool alloc deferred (free=%u largest=%u), retry next page",
              static_cast<unsigned>(index), static_cast<unsigned>(totalFreeHeap()),
              static_cast<unsigned>(largestFreeBlock()));
    }
  }

  HalFile f;
  if (!impl_->openFile(f)) {
    return false;
  }
  Obj page;
  if (!getObjByNum(impl_.get(), f, impl_->pageObjNums[index], page) || page.type != ObjType::Dict) {
    // [2026-09-09] 页对象拿不到(极少: 二次推屏时 index 错位 / 文件句柄异常)。
    //   原 return false 会一路冒泡到 PdfReaderActivity 画"Cannot render this page" —— 对"只是这一页没了"太重。
    //   改成标记降级 + 返回 true: 上层走到 countInkBytes==0 -> skip cache 分支, 显示空屏而非错误文案,
    //   且下次翻回该页会重新尝试解码(不固化失败)。此 return 早于 :4611 runPageContents, 故 Pdf::renderPage
    //   直接返回 true, PdfReaderActivity.cpp:311 的 !ok 分支不会进入。
    LOG_ERR(kTag, "renderPage %u: page object missing, skip (degraded)", static_cast<unsigned>(index));
    impl_->lastPageDegraded = true;
    return true;
  }

  // ---- 堆健康检查: 放不下流式 inflate(~9KB state + 32KB 滑窗)就走
  //      "借帧缓冲 + SD 预解压"(EPUB 章节构建同款机制, inflate 全程零堆)。----
  //      【为什么必须放在这里(页字典加载后第一步)】MediaBox/Resources 的取值
  //      本身就可能要解对象流(对象在 ObjStm 里) —— 预解压导出的 SD 临时文件
  //      要让后面每一步(loadFromObjStm → FlateSource → 解释器)都吃到;
  //      且借出/归还都会把帧缓冲抹白, 必须发生在任何绘制之前。
  std::vector<std::pair<uint32_t, std::string>> flateTemps;
  std::vector<std::pair<uint32_t, std::string>> objstmTemps;
  // SD 预解压临时文件清理守卫: 本函数【任何】return 路径都要删 SD 临时文件
  //   + 清空全局指针 —— g_flateTemps/g_objStmTemps 指向上面两个局部 vector,
  //   函数一返回它们就析构, 全局若不清空就成了悬垂指针(下次渲染解引用 → 崩溃)。
  //   (预解压块移到 MediaBox 检查之前后, pw<=1 / s<=0 两处提前 return 也会经过这里。)
  struct TempFileGuard {
    std::vector<std::pair<uint32_t, std::string>>* flate;
    std::vector<std::pair<uint32_t, std::string>>* objstm;
    ~TempFileGuard() {
      if (g_flateTemps == flate) {
        for (const auto& kv : *flate) {
          Storage.remove(kv.second.c_str());
        }
        g_flateTemps = nullptr;
      }
      if (g_objStmTemps == objstm) {
        for (const auto& kv : *objstm) {
          Storage.remove(kv.second.c_str());
        }
        g_objStmTemps = nullptr;
      }
    }
  } tempFileGuard{&flateTemps, &objstmTemps};
  {
    const size_t largest = largestFreeBlock();
    const size_t freeAll = totalFreeHeap();
    if (largest < 42u * 1024u) {
      // stack=%u 是"当前任务栈的历史最小剩余" —— 预解压链路深, 崩过一次, 必须能一眼看到余量。
      LOG_INF(kTag,
              "renderPage %u: heap tight (largest=%u free=%u stack=%u), try fb-loan pre-decompress",
              static_cast<unsigned>(index), static_cast<unsigned>(largest),
              static_cast<unsigned>(freeAll), static_cast<unsigned>(freeStackBytes()));
      preDecompressPageStreams(impl_.get(), renderer, f, page, flateTemps, objstmTemps);
      g_flateTemps = &flateTemps;
      g_objStmTemps = &objstmTemps;
    } else {
      LOG_DBG(kTag, "renderPage %u: heap ok (largest=%u free=%u stack=%u)",
              static_cast<unsigned>(index), static_cast<unsigned>(largest),
              static_cast<unsigned>(freeAll), static_cast<unsigned>(freeStackBytes()));
    }
  }

  // ---- MediaBox(默认 US Letter, 规范给的缺省值) ----
  double mb[4] = {0.0, 0.0, 612.0, 792.0};
  Obj mbox;
  if (dictGet(impl_.get(), f, page, "MediaBox", mbox) && mbox.type == ObjType::Array &&
      mbox.arr.size() >= 4) {
    for (int i = 0; i < 4; ++i) {
      mb[i] = asNum(mbox.arr[i], mb[i]);
    }
  }
  const double pw = mb[2] - mb[0];
  const double ph = mb[3] - mb[1];
  if (pw <= 1.0 || ph <= 1.0) {
    return false;
  }

  // ---- Rotate: 决定"显示时的页面朝向", 90/270 会让可视宽高互换 ----
  const double rotate = dictNum(impl_.get(), f, page, "Rotate", 0);
  const bool swap = (rotate == 90 || rotate == 270);
  const double bw = swap ? ph : pw;
  const double bh = swap ? pw : ph;

  // ---- 等比铺满(FIT): 取较小的缩放比, 保证整页可见不被裁 ----
  const double sx = static_cast<double>(canvasW) / bw;
  const double sy = static_cast<double>(canvasH) / bh;
  const float s = static_cast<float>((sx < sy) ? sx : sy);
  if (s <= 0.0f) {
    return false;
  }
  const int dw = static_cast<int>(bw * s);
  const int dh = static_cast<int>(bh * s);
  const int offX = (canvasW - dw) / 2;
  const int offY = (canvasH - dh) / 2;

  // ---- 初始 CTM: 把 PDF 的"原点左下、y 向上"翻成屏的"原点左上、y 向下" ----
  //   推导(rotate=0): X = s*x + (offX - s*x0); Y = -s*y + (offY + dh + s*y0)
  //     · 左边界 x=x0 → offX;  右边界 x=x1 → offX + dw  ✔
  //     · 上边界 y=y1 → offY;  下边界 y=y0 → offY + dh  ✔
  Mat ctm;
  if (rotate == 90) {
    // 页面顺时针转 90° 显示: 原左下角落在显示左上角 → X 由 y 决定, Y 由 x 决定
    ctm.a = 0.0f;
    ctm.b = s;
    ctm.c = s;
    ctm.d = 0.0f;
    ctm.e = static_cast<float>(offX) - static_cast<float>(mb[1]) * s;
    ctm.f = static_cast<float>(offY) - static_cast<float>(mb[0]) * s;
  } else if (rotate == 270) {
    // 逆时针 90°: X 由 (y1 - y) 决定, Y 由 (x - x0) 决定
    ctm.a = 0.0f;
    ctm.b = s;
    ctm.c = -s;
    ctm.d = 0.0f;
    ctm.e = static_cast<float>(offX) + static_cast<float>(mb[3]) * s;
    ctm.f = static_cast<float>(offY) - static_cast<float>(mb[0]) * s;
  } else if (rotate == 180) {
    ctm.a = -s;
    ctm.b = 0.0f;
    ctm.c = 0.0f;
    ctm.d = s;
    ctm.e = static_cast<float>(offX) + static_cast<float>(mb[2]) * s;
    ctm.f = static_cast<float>(offY) - static_cast<float>(mb[1]) * s;
  } else {
    ctm.a = s;
    ctm.b = 0.0f;
    ctm.c = 0.0f;
    ctm.d = -s;
    ctm.e = static_cast<float>(offX) - static_cast<float>(mb[0]) * s;
    ctm.f = static_cast<float>(offY) + static_cast<float>(dh) + static_cast<float>(mb[1]) * s;
  }

  // ---- 资源字典: 必须是左值, 解释器只持指针不拷贝(省内存) ----
  //   (预解压已在页字典加载后完成: 此处取 /Resources 若在 ObjStm 里,
  //    loadFromObjStm 会优先走 SD 临时文件, 不受碎片堆截断影响。)
  Obj pageRes;
  bool hasRes = false;
  {
    Obj res;
    if (dictGet(impl_.get(), f, page, "Resources", res) && res.type == ObjType::Dict) {
      pageRes = std::move(res);
      hasRes = true;
    }
  }

  Interp ip;
  ip.impl = impl_.get();
  ip.file = &f;
  ip.renderer = &renderer;
  ip.picker = picker;
  ip.scale = s;
  ip.canvasW = canvasW;
  ip.canvasH = canvasH;
  ip.gs.ctm = ctm;
  if (hasRes) {
    ip.resources = &pageRes;
  }

  ip.decodeDeadline = millis() + kMaxPageDecodeMs;  // [2026-09-09] 单页解码超时预算, 防病态页卡死
  const bool ok = runPageContents(impl_.get(), f, ip, page);
  LOG_DBG(kTag, "page %u ops: Tf=%u Tj=%u drawn=%u small=%u off=%u Do=%u form=%u",
          static_cast<unsigned>(index), (unsigned)ip.dbgTf, (unsigned)ip.dbgTj, (unsigned)ip.dbgDrawn,
          (unsigned)ip.dbgSmall, (unsigned)ip.dbgOff, (unsigned)ip.dbgDo, (unsigned)ip.dbgForm);
  // SD 预解压临时文件的清理由 TempFileGuard 析构统一负责(任何 return 路径都覆盖)。
  if (!ok) {
    LOG_ERR(kTag, "renderPage %u: no renderable content", static_cast<unsigned>(index));
    impl_->lastError = "No renderable content on this page";
  }
  return ok;
}

std::string Pdf::getCoverBmpPath() const { return getPageBmpPath(0); }

bool Pdf::generateCoverBmp() const {
  // PDF 没有"内嵌封面"这一概念, 封面只能是"渲染过的首页"; 没渲染过就无法凭空生成。
  return isPageCached(0);
}

std::string Pdf::getThumbBmpPath() const {
  if (impl_ == nullptr) {
    return std::string();
  }
  return impl_->cachePath + "/thumb_[HEIGHT].bmp";
}

std::string Pdf::getThumbBmpPath(int height) const {
  if (impl_ == nullptr) {
    return std::string();
  }
  return impl_->cachePath + "/thumb_" + std::to_string(height) + ".bmp";
}

bool Pdf::generateThumbBmp(int height) const {
  if (impl_ == nullptr) {
    return false;
  }
  const std::string dst = getThumbBmpPath(height);
  if (Storage.exists(dst.c_str())) {
    return true;
  }
  const std::string src = getPageBmpPath(0);
  if (!Storage.exists(src.c_str())) {
    return false;  // 首页还没渲染过: 没有可缩的源
  }
  HalFile in;
  if (!Storage.openFileForRead(kTag, src, in)) {
    return false;
  }
  HalFile out;
  if (!Storage.openFileForWrite(kTag, dst, out)) {
    in.close();
    return false;
  }
  // 逐块复制(4KB): 缩略图与首页共用同一张 1bpp BMP, 卡片绘制时会自行缩放, 无需重采样。
  uint8_t buf[4096];
  bool ok = true;
  for (;;) {
    const int n = in.read(buf, sizeof(buf));
    if (n <= 0) {
      break;
    }
    if (out.write(buf, static_cast<size_t>(n)) != static_cast<size_t>(n)) {
      ok = false;
      break;
    }
  }
  out.flush();
  out.close();
  in.close();
  return ok;
}

const char* Pdf::getLastError() const {
  return (impl_ == nullptr) ? "Out of memory" : impl_->lastError;
}
