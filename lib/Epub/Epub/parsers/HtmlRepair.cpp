// HtmlRepair.cpp -- see HtmlRepair.h for the design notes.
//
// Brings in:
//   HalStorage.h -> Storage (SD open/read/write helpers), HalFile (streaming file handle)
//   cctype       -> isalpha / isdigit / isxdigit (ASCII entity-name classification)
//   string       -> std::string (chunk buffers + value/entity accumulators)
#include "HtmlRepair.h"

#include <HalStorage.h>
#include <cctype>
#include <string>

namespace {

// Output is flushed every kChunk bytes so the heap footprint stays bounded
// regardless of input size. The whole 780KB spine never lives in RAM at once.
constexpr size_t kChunk = 4096;
// An unquoted attribute value we are about to quote is buffered until its
// terminator; cap it so a pathological value can't blow the heap (it is still
// emitted, just quoted -- correctness over cosmetics).
constexpr size_t kMaxUnquoted = 2048;
// An &...; entity candidate is accumulated until ';' or a non-name char; cap so
// a run of '&' without termination can't grow without bound.
constexpr size_t kMaxAmp = 64;

// Returns true iff `name` (the text between '&' and ';', exclusive) is a valid
// XML entity name: either a named reference ([a-zA-Z][a-zA-Z0-9]*) or a numeric
// one (&#<digits>; / &#x<hex>;) -- matching what Expat accepts so we never
// rewrite a legitimately-formed entity.
bool validEntityName(const std::string& name) {
  if (name.empty()) return false;
  if (name[0] == '#') {
    if (name.size() < 2) return false;
    size_t i = 1;
    if (name[1] == 'x' || name[1] == 'X') i = 2;
    if (i >= name.size()) return false;
    for (; i < name.size(); ++i) {
      if (!std::isxdigit(static_cast<unsigned char>(name[i]))) return false;
    }
    return true;
  }
  if (!std::isalpha(static_cast<unsigned char>(name[0]))) return false;
  for (char c : name) {
    if (!std::isalnum(static_cast<unsigned char>(c))) return false;
  }
  return true;
}

}  // namespace

bool HtmlRepair::repairFile(const std::string& inPath, const std::string& outPath) {
  HalFile in, out;
  // 作用: 打开源 HTML(只读) 与修复后目标文件(只写)。任一打开失败直接返回 false。
  if (!Storage.openFileForRead("HRP", inPath, in)) return false;
  if (!Storage.openFileForWrite("HRP", outPath, out)) return false;

  bool changed = false;
  enum class Mode { kText, kTag, kAmp };
  Mode mode = Mode::kText;
  bool afterEq = false;        // saw '=' inside a tag, deciding value quoting
  char quoteChar = 0;          // non-0 while inside a quoted value (the quote char)
  bool unqActive = false;      // collecting an unquoted value into unqVal
  std::string unqVal;          // buffered unquoted value (not yet emitted)
  std::string ampBuf;          // entity candidate, starts with '&'
  std::string outBuf;          // streaming output accumulator
  outBuf.reserve(kChunk);

  // 作用: 把累积的输出刷到 SD, 释放 outBuf, 保持堆占用恒定。
  auto flush = [&]() {
    if (!outBuf.empty()) {
      out.write(outBuf.data(), outBuf.size());
      outBuf.clear();
    }
  };
  // 作用: 一个未引号属性值结束 -> 用双引号包起来写出, 并标记已修改。
  auto closeValue = [&]() {
    outBuf += '"';
    outBuf += unqVal;
    outBuf += '"';
    unqVal.clear();
    unqActive = false;
    changed = true;
  };
  // 作用: 一个不成形的 '&' -> 转义为 &amp; 并保留后续字符为纯文本。
  auto flushAmpStray = [&]() {
    outBuf += "&amp;";
    outBuf += ampBuf.substr(1);
    ampBuf.clear();
    mode = Mode::kText;
    changed = true;
  };
  // 作用: 一个合法实体(&amp; / &nbsp; / &#160; / &copy;...) -> 原样保留, 交由
  //       Expat 的 defaultHandlerExpand 处理(不标记为已修改)。
  auto flushAmpValid = [&]() {
    outBuf += ampBuf;
    ampBuf.clear();
    mode = Mode::kText;
  };

  uint8_t buf[kChunk];
  int n;
  // 作用: 分块读取整份 HTML, 逐字符驱动状态机; 跨块状态由上面的变量持有, 故
  //       单行 780KB 的超大 book.html 也能在固定内存窗口内修复。
  while ((n = in.read(buf, kChunk)) > 0) {
    for (int i = 0; i < n; ++i) {
      const char c = static_cast<char>(buf[i]);

      // ---- AMP mode: inside a '&...' entity candidate ----
      if (mode == Mode::kAmp) {
        ampBuf += c;
        if (c == ';') {
          if (ampBuf.size() >= 3 && validEntityName(ampBuf.substr(1, ampBuf.size() - 2))) {
            flushAmpValid();
          } else {
            flushAmpStray();
          }
        } else if (!(std::isalpha(static_cast<unsigned char>(c)) ||
                     std::isdigit(static_cast<unsigned char>(c)) || c == '#')) {
          flushAmpStray();
        } else if (ampBuf.size() > kMaxAmp) {
          flushAmpStray();
        }
        continue;
      }

      // ---- TAG mode: inside '<' ... '>' ----
      if (mode == Mode::kTag) {
        // (1) Currently inside a quoted value: copy verbatim until the matching quote.
        //     The closing quote is emitted here; `continue` so the normal-scan block
        //     below does NOT re-scan it (that would emit a second '"').
        if (quoteChar != 0) {
          outBuf += c;
          if (c == quoteChar) quoteChar = 0;
          if (outBuf.size() >= kChunk) flush();
          continue;
        }
        // (2) Currently collecting an unquoted value: wait for its terminator. On
        //     termination we emit it quoted and then let c fall through to the
        //     normal-scan block (c is a normal tag char now).
        if (unqActive) {
          if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v' ||
              c == '>' || c == '/') {
            closeValue();
          } else {
            unqVal += c;
            if (unqVal.size() > kMaxUnquoted) {
              closeValue();  // cap reached; emit and treat c as a normal tag char
            } else {
              continue;  // still inside value -> buffered, not yet emitted
            }
          }
          // fall through to (3): handle c as a normal tag char
        }
        // (3) Normal tag scanning (not inside any value). Handle c as a tag char.
        if (c == '=') {
          outBuf += c;
          afterEq = true;
        } else if (afterEq) {
          afterEq = false;
          if (c == '"' || c == '\'') {
            quoteChar = c;
            outBuf += c;
          } else if (c == '>') {
            outBuf += "\"\"";
            outBuf += c;
            mode = Mode::kText;
          } else if (c == '/') {
            outBuf += "\"\"";
            outBuf += c;
          } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            outBuf += "\"\"";  // empty unquoted value -> emit ""
          } else {
            unqActive = true;
            unqVal = c;  // unquoted value starts immediately after '='
          }
        } else if (c == '>') {
          outBuf += c;
          mode = Mode::kText;
        } else if (c == '/') {
          outBuf += c;
        } else {
          outBuf += c;
        }
        if (outBuf.size() >= kChunk) flush();
        continue;
      }

      // ---- TEXT mode: outside tags ----
      if (c == '<') {
        mode = Mode::kTag;
        afterEq = false;
        quoteChar = 0;
        unqActive = false;
        unqVal.clear();
        outBuf += c;
      } else if (c == '&') {
        mode = Mode::kAmp;
        ampBuf = "&";
      } else {
        outBuf += c;
      }
      if (outBuf.size() >= kChunk) flush();
    }
  }

  // Finalize any pending state at EOF.
  if (unqActive) closeValue();
  if (!ampBuf.empty()) flushAmpStray();
  flush();

  out.close();
  in.close();

  if (!changed) {
    // No repair was needed: drop the (identical) output so callers see a clean
    // "no-op" signal and never reparse an unchanged file.
    Storage.remove(outPath.c_str());
    return false;
  }
  return true;
}
