// lib/Encoding 的 host 回归测试(不在固件里编译)。
//
// 跑法(在仓库根目录):
//   clang++ -std=c++20 -fsanitize=address,undefined \
//     -Ilib/Encoding -Ilib/Utf8 \
//     lib/Encoding/tests/encoding_host_test.cpp \
//     lib/Encoding/Encoding.cpp lib/Encoding/EncodingTables.cpp \
//     -o /tmp/enc_test && /tmp/enc_test
//
// 说明: 文件里自带 utf8AppendCodepoint / utf8NextCodepoint 两个桩, 与设备端
// lib/Utf8 的实现等价, 这样测试不必链接固件特有代码。表结构变了(gen_encoding_tables.py)
// 或改了探测逻辑, 都应重跑本测试。
#include "Encoding.h"
#include <cstdio>
#include <cstring>
#include <string>

// 作用: host 测试桩, 与 lib/Utf8/Utf8.cpp 的实现等价, 只为不引入设备端依赖。
void utf8AppendCodepoint(uint32_t cp, std::string& out) {
  if (cp < 0x80) out.push_back((char)cp);
  else if (cp < 0x800) { out.push_back((char)(0xC0|(cp>>6))); out.push_back((char)(0x80|(cp&0x3F))); }
  else if (cp < 0x10000) { out.push_back((char)(0xE0|(cp>>12))); out.push_back((char)(0x80|((cp>>6)&0x3F))); out.push_back((char)(0x80|(cp&0x3F))); }
  else { out.push_back((char)(0xF0|(cp>>18))); out.push_back((char)(0x80|((cp>>12)&0x3F))); out.push_back((char)(0x80|((cp>>6)&0x3F))); out.push_back((char)(0x80|(cp&0x3F))); }
}


// 作用: utf8NextCodepoint 桩, 与设备端实现一致: 解出一个码位并推进指针。
uint32_t utf8NextCodepoint(const unsigned char** s) {
  const unsigned char* p = *s;
  uint32_t cp = 0; int extra = 0;
  if (*p < 0x80) { cp = *p; extra = 0; }
  else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; extra = 1; }
  else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; extra = 2; }
  else if ((*p & 0xF8) == 0xF0) { cp = *p & 0x07; extra = 3; }
  else { cp = 0xFFFD; }
  p++;
  for (int i = 0; i < extra; i++) { cp = (cp << 6) | (*p & 0x3F); p++; }
  *s = p;
  return cp;
}

static int fails = 0;
static void check(const char* name, const std::string& got, const char* want) {
  bool ok = (got == want);
  printf("%-28s %s  got=%s\n", name, ok ? "PASS" : "FAIL", got.c_str());
  if (!ok) { printf("    want=%s\n", want); fails++; }
}

int main() {
  using namespace encoding;
  std::string out; Type t;

  // GBK: "中文测试"
  const uint8_t gbk[] = {0xD6,0xD0,0xCE,0xC4,0xB2,0xE2,0xCA,0xD4};
  out.clear();
  transcodeToUtf8(gbk, sizeof(gbk), out, &t);
  check("GBK detect", std::string(t==Type::Gbk?"Gbk":"other"), "Gbk");
  check("GBK decode", out, "\xE4\xB8\xAD\xE6\x96\x87\xE6\xB5\x8B\xE8\xAF\x95");

  // Shift-JIS: "こんにちは"
  const uint8_t sjis[] = {0x82,0xB1,0x82,0xF1,0x82,0xC9,0x82,0xBF,0x82,0xCD};
  out.clear();
  transcodeToUtf8(sjis, sizeof(sjis), out, &t);
  check("SJIS detect", std::string(t==Type::ShiftJis?"ShiftJis":"other"), "ShiftJis");
  check("SJIS decode", out, "\xE3\x81\x93\xE3\x82\x93\xE3\x81\xAB\xE3\x81\xA1\xE3\x81\xAF");

  // Shift-JIS 半角片假名 ｱｲｳ
  const uint8_t kana[] = {0xB1,0xB2,0xB3};
  out.clear();
  transcodeToUtf8(kana, sizeof(kana), out, &t);
  check("SJIS halfwidth kana", out, "\xEF\xBD\xB1\xEF\xBD\xB2\xEF\xBD\xB3");

  // UTF-8 直通 + BOM
  const uint8_t u8[] = {0xEF,0xBB,0xBF,'H','e',0xC3,0xA9,'o'};
  out.clear();
  transcodeToUtf8(u8, sizeof(u8), out, &t);
  check("UTF8 BOM skipped", out, "He\xC3\xA9o");
  check("UTF8 detect", std::string(t==Type::Utf8?"Utf8":"other"), "Utf8");

  // 纯 ASCII
  const uint8_t asc[] = {'a','b','c'};
  out.clear();
  transcodeToUtf8(asc, sizeof(asc), out, &t);
  check("ASCII passthrough", out, "abc");

  // UTF-16LE with BOM
  const uint8_t u16[] = {0xFF,0xFE,'A',0x00,'B',0x00};
  out.clear();
  transcodeToUtf8(u16, sizeof(u16), out, &t);
  check("UTF16LE decode", out, "AB");


  // byteMap: GBK "中文abc" -> 每 3 个汉字 2 源字节, 3 个 ASCII 各 1 源字节
  {
    const uint8_t g[] = {0xD6,0xD0,0xCE,0xC4,'a','b','c'};  // 中文abc, 源共 7 字节
    std::string o; std::vector<uint16_t> m;
    decodeToUtf8(g, sizeof(g), Type::Gbk, o, &m);
    printf("map: out=%zu bytes, map=%zu, first=[", o.size(), m.size());
    for (size_t i = 0; i < m.size(); i++) printf("%u%s", m[i], i+1<m.size()?",":"");
    printf("]\n");
    bool ok = (o.size() == 9) && (m.size() == 10) &&
              m[0]==0 && m[1]==0 && m[2]==0 &&
              m[3]==2 && m[4]==2 && m[5]==2 &&
              m[6]==4 && m[7]==5 && m[8]==6 && m[9]==7;
    printf("%-28s %s\n", "byteMap mapping", ok ? "PASS" : "FAIL");
    if (!ok) fails++;
  }

  printf("\n%s\n", fails ? "*** FAILURES ***" : "all passed");
  return fails;
}
