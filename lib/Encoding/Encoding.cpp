#include "Encoding.h"

// 本文件引入的头文件及其提供的【宏 / 类型 / 函数】:
//   "Encoding.h"  → 本库对外接口: Type 枚举、bomLength()/detect()/decodeToUtf8()/
//                   transcodeToUtf8(), 以及段表 kGbkRuns/kSjisRuns 的 extern 声明
//   <Utf8.h>      → utf8AppendCodepoint(cp, out), 把码位编成 UTF-8 追加进 std::string;
//                   REPLACEMENT_GLYPH(0xFFFD) 宏仍在(字体回退等处用), 但 [2026-10-26 v8]
//                   起 DBCS 解码对无法映射的字节改为【跳过不产出】, 不再写替换符
//   <cstdint>     → uint8_t/uint16_t/uint32_t, 段表元素与计数
//   <cstddef>     → size_t, 缓冲区长度

#include <Utf8.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace encoding {
namespace {

// 【作用】在"内码连续 + Unicode 连续"的段表里二分查找一个双字节内码。
// 【入参】runs: 扁平三元组数组 [first, last, uniStart, ...];
//         count: 段数; code: 待查内码(首字节 << 8 | 次字节)。
// 【返回值】命中的 Unicode 码位; 0 表示未命中(Unicode 不存在 U+0000 的映射, 故 0 可作哨兵)。
uint32_t lookupRun(const uint16_t* runs, uint32_t count, uint16_t code) {
  uint32_t lo = 0;
  uint32_t hi = count;  // 开区间
  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2;
    const uint16_t first = runs[mid * 3];
    if (code < first) {
      hi = mid;
    } else if (code > runs[mid * 3 + 1]) {
      lo = mid + 1;
    } else {
      // 落在 [first, last] 内: 段内两者同步递增, 直接线性换算。
      return static_cast<uint32_t>(runs[mid * 3 + 2]) + (code - first);
    }
  }
  return 0;
}

// 【作用】严格校验一段字节是不是合法 UTF-8, 用于在无 BOM 时把它与 GBK/Shift-JIS 分开。
//        GBK/Shift-JIS 的中文双字节几乎必然含 0x80-0xFF 的续字节模式错误, 命中率很高。
// 【入参】data/len: 待校验缓冲区;
//         allowTruncatedTail: true 时允许末尾存在一个不完整的多字节序列
//         (采样窗口常把字符切成两半, 不能因此判成非法)。
// 【返回值】true 表示是合法 UTF-8。
bool isValidUtf8(const uint8_t* data, size_t len, bool allowTruncatedTail) {
  size_t i = 0;
  while (i < len) {
    const uint8_t b = data[i];
    size_t extra;
    uint32_t cp;
    uint32_t minCp;
    if (b < 0x80) {
      i++;
      continue;
    } else if ((b & 0xE0) == 0xC0) {
      extra = 1;
      cp = b & 0x1Fu;
      minCp = 0x80;
    } else if ((b & 0xF0) == 0xE0) {
      extra = 2;
      cp = b & 0x0Fu;
      minCp = 0x800;
    } else if ((b & 0xF8) == 0xF0) {
      extra = 3;
      cp = b & 0x07u;
      minCp = 0x10000;
    } else {
      return false;  // 0x80-0xBF 开头的孤立续字节, 或 0xF8+ 的超长序列
    }

    if (i + extra >= len) {
      // 序列被采样窗口截断: 允许时视为结束, 不允许时视为非法。
      return allowTruncatedTail;
    }
    for (size_t k = 1; k <= extra; k++) {
      const uint8_t c = data[i + k];
      if ((c & 0xC0) != 0x80) return false;  // 续字节必须 10xxxxxx
      cp = (cp << 6) | (c & 0x3Fu);
    }
    if (cp < minCp) return false;                     // 超长编码(如 C0 80 表示 NUL)
    if (cp > 0x10FFFF) return false;                  // 超出 Unicode 上界
    if (cp >= 0xD800 && cp <= 0xDFFF) return false;   // UTF-8 里不允许出现代理项
    i += extra + 1;
  }
  return true;
}

// 评估窗口: 只在文件开头取样, 既能拿到统计特征, 又不会在设备端撑出大缓冲。
constexpr size_t kEvalBytes = 4096;

// 【作用】试解一段字节并统计两个判据, 用于 GBK 与 Shift-JIS 二选一。
//        之所以不能只比"能不能解释得通": 两者的双字节区高度重叠 —— 日文的
//        "こんにちは"(82 B1 82 F1...)在 GBK 里也全都是合法(生僻)汉字, 光看
//        有效性会一边倒地判成 GBK。真正可靠的区分特征是**假名**: 日文文本必然
//        出现平假名/片假名(U+3040-30FF), 而假名在 GBK 解出来只能是偶发汉字。
// 【入参】data/len: 采样区(内部会截断到 kEvalBytes); kind: 候选编码;
//         badChars: 输出型引用, 解不出来而跳过的源字节数(v8 前是数输出里的 U+FFFD 个数,
//                   两者逐字节等价: 旧版每个坏字节恰好产出一个替换符);
//         kanaChars: 输出型引用, 解出假名的个数(日文强特征)。
// 【返回值】无。
void evaluateCandidate(const uint8_t* data, size_t len, Type kind, uint32_t& badChars,
                       uint32_t& kanaChars) {
  badChars = 0;
  kanaChars = 0;
  if (len > kEvalBytes) len = kEvalBytes;

  std::string decoded;
  // [2026-10-26 探测期 OOM 修复] 上界从 2× 修正为 3×: DBCS 双字节源 → 3B UTF-8(1.5×源字节),
  //   但 SJIS 候选试解 GBK 数据时大量 0xA1-0xDF 落入半角片假名规则(单字节源 → 3B 输出),
  //   坏字节 U+FFFD 同为 3B/源字节 → 最坏 3×。旧 2× reserve 不够 → 中途 _M_mutate 扩容
  //   需要 old+new 同瞬连续块(8KB+16KB=24KB) → 紧堆(《良陈美锦》开书)下 operator new
  //   抛 bad_alloc → -fno-exceptions 无 handler → terminate→abort(2026-10-26 14:20 崩溃,
  //   addr2line: appendDbcs:192→emitCodepoint:132→_M_mutate→operator new)。
  //   一次 reserve 到位后 decode 途中零分配, 峰值也从 24KB 降到 12KB。
  decoded.reserve(len * 3 + 16);  // 双字节→3B UTF-8 上界 + 哨兵余量
  // [2026-10-26 v8] badChars 改由跳过计数直供: 解码层不再产出 U+FFFD, 扫输出数替换符恒为 0,
  //   探测打分(detect 的 gbkBadPct/sjisBadPct)会失明 —— 跳过计数与旧 U+FFFD 计数逐字节等价。
  size_t skipped = 0;
  decodeToUtf8(data, len, kind, decoded, nullptr, &skipped);
  badChars = static_cast<uint32_t>(skipped);

  const unsigned char* p = reinterpret_cast<const unsigned char*>(decoded.c_str());
  while (*p != '\0') {
    // 作用: utf8NextCodepoint(&p) 解出一个码位并把 p 推进到下一个字符开头。
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp >= 0x3040 && cp <= 0x30FF) {
      kanaChars++;  // 平假名 + 片假名
    }
  }
}

// 【作用】往 out 追加一个码位的 UTF-8, 并在需要时同步维护字节映射表。
// 【入参】cp: 码位; srcPos: 该码位对应的源字节偏移; out: 输出;
//         map: 可为 nullptr; 非 null 时为新增的每个字节登记 srcPos。
// 【返回值】无。
void emitCodepoint(uint32_t cp, size_t srcPos, std::string& out, std::vector<uint16_t>* map) {
  const size_t before = out.size();
  // 作用: utf8AppendCodepoint(cp, out) 把码位编成 1-4 字节 UTF-8 追加进 out。
  utf8AppendCodepoint(cp, out);
  if (map != nullptr) {
    for (size_t k = before; k < out.size(); k++) {
      map->push_back(static_cast<uint16_t>(srcPos));
    }
  }
}

// 【作用】把 UTF-16 解码成 UTF-8 追加进 out, 处理代理对。
// 【入参】src/len: 源字节(可为奇数, 尾部残字节丢弃); littleEndian: 字节序; out: 输出;
//         map: 可为 nullptr 的字节映射表。
// 【返回值】无。
void appendUtf16(const uint8_t* src, size_t len, bool littleEndian, std::string& out,
                 std::vector<uint16_t>* map) {
  size_t i = 0;
  while (i + 1 < len) {
    // 作用: 按字节序拼出 UTF-16 码元 —— 小端是低字节在前, 大端是高字节在前。
    const uint16_t unit = littleEndian ? static_cast<uint16_t>(src[i] | (src[i + 1] << 8))
                                       : static_cast<uint16_t>((src[i] << 8) | src[i + 1]);
    uint32_t cp = unit;
    if (unit >= 0xD800 && unit <= 0xDBFF && i + 3 < len) {
      const uint16_t low = littleEndian ? static_cast<uint16_t>(src[i + 2] | (src[i + 3] << 8))
                                        : static_cast<uint16_t>((src[i + 2] << 8) | src[i + 3]);
      if (low >= 0xDC00 && low <= 0xDFFF) {
        // 作用: 代理对合成增补平面码位(如 emoji): cp = 0x10000 + (hi-0xD800)*0x400 + (lo-0xDC00)
        cp = 0x10000u + ((static_cast<uint32_t>(unit) - 0xD800u) << 10) + (low - 0xDC00u);
        i += 2;
      }
    }
    emitCodepoint(cp, i, out, map);
    i += 2;
  }
  if (map != nullptr) map->push_back(static_cast<uint16_t>(len));  // 哨兵: 全部消耗
}

// 【作用】把一个双字节编码(GBK / Shift-JIS)解码成 UTF-8 追加进 out。
// 【入参】src/len: 源字节; runs/runCount: 对应编码的段表; sjis: true 时启用半角片假名规则;
//         out: 输出; skipped: 可为 nullptr 的输出型计数器, 统计"无法映射而跳过"的源字节数
//         (坏字节率判据, 供探测打分与阅读器垃圾区检测使用)。
// 【返回值】无。
void appendDbcs(const uint8_t* src, size_t len, const uint16_t* runs, uint32_t runCount, bool sjis,
                std::string& out, std::vector<uint16_t>* map, size_t* skipped) {
  size_t i = 0;
  while (i < len) {
    const uint8_t b = src[i];
    if (b < 0x80) {
      out.push_back(static_cast<char>(b));  // ASCII 在两个编码里都与 UTF-8 同形
      if (map != nullptr) map->push_back(static_cast<uint16_t>(i));
      i++;
      continue;
    }
    if (sjis && b >= 0xA1 && b <= 0xDF) {
      // 作用: Shift-JIS 单字节半角片假名是线性的: 0xA1 + n -> U+FF61 + n。
      emitCodepoint(0xFF61u + (b - 0xA1u), i, out, map);
      i++;
      continue;
    }
    if (i + 1 < len) {
      const uint16_t code = static_cast<uint16_t>((static_cast<uint16_t>(b) << 8) | src[i + 1]);
      const uint32_t uni = lookupRun(runs, runCount, code);
      if (uni != 0) {
        emitCodepoint(uni, i, out, map);
        i += 2;
        continue;
      }
    }
    // [2026-10-26 v8 跳过坏字节] 未命中的字节: 不产出任何输出(旧版在此写 U+FFFD), 只吃掉
    //   一个字节, 从下一个字节重新同步 —— 与旧行为完全相同的同步语义(坏字节从不会吞掉
    //   后面整行), 区别仅在输出里不再出现替换符。好字符照常解码显示, 坏字符直接消失。
    //   计入 skipped 供上层判"这段是不是垃圾区"(二进制垃圾按 DBCS 解, 跳过率必然极高)。
    if (skipped != nullptr) (*skipped)++;
    i++;
  }
  if (map != nullptr) map->push_back(static_cast<uint16_t>(len));  // 哨兵: 全部消耗
}

}  // namespace

size_t bomLength(const uint8_t* data, size_t len) {
  if (data == nullptr || len < 2) return 0;
  if (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) return 3;  // UTF-8 BOM
  if (data[0] == 0xFF && data[1] == 0xFE) return 2;                                 // UTF-16LE
  if (data[0] == 0xFE && data[1] == 0xFF) return 2;                                 // UTF-16BE
  return 0;
}

Type detect(const uint8_t* data, size_t len) {
  if (data == nullptr || len == 0) return Type::Unknown;

  // BOM 是最强证据, 有就直接采信。
  if (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) return Type::Utf8;
  if (len >= 2 && data[0] == 0xFF && data[1] == 0xFE) return Type::Utf16Le;
  if (len >= 2 && data[0] == 0xFE && data[1] == 0xFF) return Type::Utf16Be;

  // 无 BOM: 先试 UTF-8 严格校验。末尾允许被采样截断。
  if (isValidUtf8(data, len, true)) return Type::Utf8;

  // 不是 UTF-8: 分别用 GBK 和 Shift-JIS 试解, 先看谁解出假名(日文), 再看谁坏字节少。
  uint32_t gbkBad = 0;
  uint32_t gbkKana = 0;
  uint32_t sjisBad = 0;
  uint32_t sjisKana = 0;
  evaluateCandidate(data, len, Type::Gbk, gbkBad, gbkKana);
  evaluateCandidate(data, len, Type::ShiftJis, sjisBad, sjisKana);

  const size_t evalLen = len > kEvalBytes ? kEvalBytes : len;
  if (evalLen == 0) return Type::Unknown;

  // 假名是日文的独有强特征: 至少出现 2 个、且明显多于另一方的解, 就判日文。
  if (sjisKana >= 2 && sjisKana > gbkKana) return Type::ShiftJis;
  if (gbkKana >= 2 && gbkKana > sjisKana) return Type::Gbk;

  // 都没有假名: 比谁解释得更干净(坏字节更少)。中文 TXT 用 Shift-JIS 解会大片
  // 落空(GBK 常用区 0xB0-0xF7 不在 Shift-JIS 的首字节范围内), 反之亦然。
  const uint32_t gbkBadPct = (gbkBad * 100) / static_cast<uint32_t>(evalLen);
  const uint32_t sjisBadPct = (sjisBad * 100) / static_cast<uint32_t>(evalLen);
  if (gbkBadPct > 50 && sjisBadPct > 50) return Type::Unknown;  // 两种都解释不了
  if (sjisBad < gbkBad) return Type::ShiftJis;
  return Type::Gbk;
}

// [2026-10-26 v8] 旧 4 参便捷重载已删除: 5 参版 byteMap/skippedBytes 均带默认值 nullptr,
//   4 参调用形式直接命中默认参数。保留两个重载会造成 4 参调用二义性(编译错误:
//   call of overloaded 'decodeToUtf8(...)' is ambiguous)。
bool decodeToUtf8(const uint8_t* src, size_t len, Type enc, std::string& out,
                  std::vector<uint16_t>* byteMap, size_t* skippedBytes) {
  if (src == nullptr) return false;
  if (skippedBytes != nullptr) *skippedBytes = 0;
  if (byteMap != nullptr) {
    byteMap->clear();
    // [2026-10-24 内存修复] 预分配映射表容量: 不 reserve 时 push_back 逐次扩容(1→2→4→...),
    //   每次都要 realloc + 搬移旧表; 紧堆(300KB 无 PSRAM)下中途某次扩容失败 → operator new 抛
    //   bad_alloc → -fno-exceptions 下直接 std::terminate→abort。
    //   一次性 reserve 到位后, 后续 push_back 不再分配, 消除增长路径上的抛点。
    // [2026-10-26 上界修正] 旧 reserve(len+1) 只算"1 源字节→1 输出字节"的恒等情形。DBCS 解码
    //   最坏是【1 源字节 → 3 输出字节】(坏字节 U+FFFD 与 SJIS 半角假名均为 3B UTF-8, 每个输出
    //   字节登记 1 条映射, 见 emitCodepoint), 即最多 3*len+1 条 + 1 哨兵。旧上界在 U+FFFD 风暴
    //   (《良陈美锦》2MB 垃圾区)下严重不足 → 解码中途 _M_realloc_append 反复扩容 → 紧堆下
    //   new 失败 abort(2026-10-26 14:40 崩溃, addr2line: appendDbcs:199→emitCodepoint:142→
    //   vector<uint16_t>::_M_realloc_append)。3× 一次到位后解码途中零分配。
    //   [2026-10-26 v8] 坏字节已改为跳过不产出, 但 SJIS 半角假名仍 1 源字节→3B 输出,
    //   3× 上界不变, reserve 维持。
    byteMap->reserve(len * 3 + 2);
  }
  if (len == 0) {
    if (byteMap != nullptr) byteMap->push_back(0);
    return true;
  }

  switch (enc) {
    case Type::Utf8:
    case Type::Unknown:
      // 无法判定或本身就是 UTF-8: 原样追加, 保持改动前的行为; 映射是恒等的。
      out.append(reinterpret_cast<const char*>(src), len);
      if (byteMap != nullptr) {
        for (size_t k = 0; k <= len; k++) {
          byteMap->push_back(static_cast<uint16_t>(k));
        }
      }
      return true;
    case Type::Utf16Le:
      appendUtf16(src, len, true, out, byteMap);
      return true;
    case Type::Utf16Be:
      appendUtf16(src, len, false, out, byteMap);
      return true;
    case Type::Gbk:
      appendDbcs(src, len, kGbkRuns, kGbkRunsCount, false, out, byteMap, skippedBytes);
      return true;
    case Type::ShiftJis:
      appendDbcs(src, len, kSjisRuns, kSjisRunsCount, true, out, byteMap, skippedBytes);
      return true;
  }
  return false;
}

bool transcodeToUtf8(const uint8_t* src, size_t len, std::string& out, Type* detected) {
  if (src == nullptr) return false;
  const Type type = detect(src, len);
  if (detected != nullptr) *detected = type;
  const size_t skip = bomLength(src, len);  // BOM 是字节序标记, 不是正文
  return decodeToUtf8(src + skip, len - skip, type, out);
}

const char* typeName(Type type) {
  switch (type) {
    case Type::Utf8:
      return "UTF-8";
    case Type::Utf16Le:
      return "UTF-16LE";
    case Type::Utf16Be:
      return "UTF-16BE";
    case Type::Gbk:
      return "GBK";
    case Type::ShiftJis:
      return "Shift-JIS";
    case Type::Unknown:
      break;
  }
  return "Unknown";
}

}  // namespace encoding
