#include "Mobi.h"

#include <Logging.h>
#include <cstdio>
#include <cstring>
#include <esp_heap_caps.h>  // esp_get_free_heap_size(): buildOpf OOM 诊断用, 定位无 PSRAM 设备拼 OPF 时的空闲堆

// 引入头文件及其提供的【宏/类型/函数】
// Logging.h  -> LOG_ERR / LOG_DBG(解析失败/跳过记录时打点)
// cstdio     -> snprintf(生成 content_NNN.xhtml / cNN 等编号文件名)
// cstring    -> strlen(字符串字面量长度, 写 zip 用)
// Mobi.h     -> 类声明与字段
// HalStorage.h(经 Mobi.h) -> HalFile / Storage(读 MOBI、写临时 EPUB)
// ZipWriter.h(经 Mobi.h)  -> ZipWriter(写 stored ZIP)

namespace {

// 【作用】从字节序列(大端)读取 32 位无符号整数。
// 【入参】b=字节容器; off=起始偏移。
// 【返回值】uint32_t 大端解出的整数。
uint32_t be32(const std::vector<uint8_t>& b, size_t off) {
  return (static_cast<uint32_t>(b[off]) << 24) | (static_cast<uint32_t>(b[off + 1]) << 16) |
         (static_cast<uint32_t>(b[off + 2]) << 8) | static_cast<uint32_t>(b[off + 3]);
}

}  // namespace

Mobi::Mobi(std::string filepath, const std::string& cacheDir)
    : filepath_(std::move(filepath)), tempEpubPath_(tempEpubPathFor(filepath_, cacheDir)) {
  // uuid_ 仅用于 OPF 的 dc:identifier, 内容无语义, 取路径哈希保证稳定即可。
  uuid_ = std::to_string(std::hash<std::string>{}(filepath_));
}

std::string Mobi::tempEpubPathFor(const std::string& mobiPath, const std::string& cacheDir) {
  // 路径由 mobi 路径哈希决定 -> 同一文件多次打开得到同一临时 EPUB, Epub 缓存(book.bin)可命中。
  return cacheDir + "/mobi_" + std::to_string(std::hash<std::string>{}(mobiPath)) + ".epub";
}

bool Mobi::readPdbHeader(HalFile& file) {
  // PDB 头固定 78 字节: 0-32 name, 32-76 各种属性字段, 76-78 numRecords(大端 uint16)。
  uint8_t hdr[78];
  // 作用: 把文件读指针移回起始, 准备读取 78 字节 PDB 头。
  if (!file.seekSet(0)) return false;
  // 作用: 一次性读入 78 字节 PDB 头到 hdr。
  if (file.read(hdr, sizeof(hdr)) != sizeof(hdr)) return false;

  // 作用: 在偏移 76 处读取大端 uint16 的 numRecords(后续记录偏移表的长度)。
  pdbRecordCount_ = (static_cast<int>(hdr[76]) << 8) | static_cast<int>(hdr[77]);

  // 合理性校验: 记录数异常(损坏文件)直接拒绝, 避免分配超大偏移表。
  if (pdbRecordCount_ <= 0 || pdbRecordCount_ > 100000) {
    LOG_ERR("MOBI", "Implausible PDB record count: %d", pdbRecordCount_);
    return false;
  }

  // 记录项表: 每项 8 字节(4 字节绝对偏移 BE32 + 1 字节属性 + 3 字节唯一 ID), 紧跟在 78 字节头之后。
  const size_t tableBytes = static_cast<size_t>(pdbRecordCount_) * 8;
  std::vector<uint8_t> table(tableBytes);
  // 作用: 读入 numRecords*8 字节的记录偏移表。
  if (file.read(table.data(), tableBytes) != static_cast<int>(tableBytes)) return false;

  recordOffsets_.resize(pdbRecordCount_);
  for (int i = 0; i < pdbRecordCount_; ++i) {
    const uint8_t* e = table.data() + static_cast<size_t>(i) * 8;
    // 作用: 每项前 4 字节为绝对文件偏移(大端), 直接作为该 PDB 记录的起点。
    recordOffsets_[i] = (static_cast<uint32_t>(e[0]) << 24) | (static_cast<uint32_t>(e[1]) << 16) |
                        (static_cast<uint32_t>(e[2]) << 8) | static_cast<uint32_t>(e[3]);
  }
  return true;
}

bool Mobi::parseRecord0(HalFile& file) {
  if (pdbRecordCount_ < 1) return false;

  // record 0(BOOKMOBI 头)长度 = 下一条记录偏移 - 本记录偏移。
  const uint32_t rec0Start = recordOffsets_[0];
  const uint32_t rec0Len = (pdbRecordCount_ > 1) ? (recordOffsets_[1] - rec0Start) : 65536u;
  std::vector<uint8_t> rec0(rec0Len);
  // 作用: 把读指针移到 record 0 起点, 读入整段 BOOKMOBI 头。
  file.seekSet(rec0Start);
  const int got = static_cast<int>(file.read(rec0.data(), rec0Len));
  if (got <= 0) return false;
  rec0.resize(static_cast<size_t>(got));

  // ---- PalmDOC 头(占 record 0 前 16 字节)----
  if (rec0.size() < 16) return false;
  // 作用: 偏移 0 读 compression(大端 uint16): 1=无压缩, 2=PalmDOC。
  compression_ = static_cast<uint16_t>((static_cast<uint16_t>(rec0[0]) << 8) | rec0[1]);
  // 作用: 偏移 4 读 textLength(大端 uint32)=解压后全文长度。
  textLength_ = be32(rec0, 4);
  // 作用: 偏移 8 读 recordCount(大端 uint16)=文本记录数。
  //   注意: PalmDOC 头布局为 0:2 compression / 2:4 unused / 4:8 textLength(uint32) / 8:10 recordCount(uint16)
  //         / 10:12 recordSize(uint16) / 12:14 encryptionType。原代码误读 6:8 实为 textLength 低 16 位, 得到垃圾记录数。
  textRecordCount_ = static_cast<uint16_t>((static_cast<uint16_t>(rec0[8]) << 8) | rec0[9]);
  // 作用: 偏移 10 读 recordSize(大端 uint16)=单记录解压后最大字节。
  //   原代码误读 8:10 实为真实 recordCount(191), 导致 recordSize 也错。
  recordSize_ = static_cast<uint16_t>((static_cast<uint16_t>(rec0[10]) << 8) | rec0[11]);
  // 作用: 偏移 12 读 encryptionType(大端 uint16): 0=无, 非 0=DRM。
  encryptionType_ = static_cast<uint16_t>((static_cast<uint16_t>(rec0[12]) << 8) | rec0[13]);

  // ---- MOBI 头(从 record 0 偏移 16 起)----
  if (rec0.size() < 16 + 20) return false;
  // 作用: 校验 MOBI 头 magic "MOBI"(偏移 16)。
  if (!(rec0[16] == 'M' && rec0[17] == 'O' && rec0[18] == 'B' && rec0[19] == 'I')) return false;
  // 作用: 偏移 20 读 headerLength(大端 uint32), EXTH 紧跟在 MOBI 头之后。
  const uint32_t mobiHeaderLen = be32(rec0, 20);
  // 作用: 偏移 24 读 mobiType(大端 uint32): 2=旧版, 232/248=KF8。
  mobiType_ = be32(rec0, 24);
  // 作用: 偏移 28 读 encoding(大端 uint32): 1252=cp1252, 65001=UTF-8。
  encoding_ = be32(rec0, 28);
  // 作用: 偏移 80 读 firstNonBook(大端 uint32): 首个非正文(图片等)记录序号。
  if (rec0.size() >= 84) firstNonBook_ = be32(rec0, 80);
  // 作用: 偏移 84 读 fullNameOffset(大端 uint32), 书名文本相对 record 0 起点的偏移。
  if (rec0.size() >= 92) {
    const uint32_t fullNameOff = be32(rec0, 84);
    const uint32_t fullNameLen = be32(rec0, 88);
    if (fullNameOff + fullNameLen <= rec0.size() && fullNameLen > 0) {
      fullName_.assign(reinterpret_cast<const char*>(rec0.data() + fullNameOff), fullNameLen);
    }
  }
  // 作用: 偏移 128 读 exthFlags(大端 uint32), bit6(0x40)表示存在 EXTH。
  uint32_t exthFlags = 0;
  if (rec0.size() >= 132) exthFlags = be32(rec0, 128);
  // 作用: 偏移 242 读 extraDataFlags(大端 uint16), 低 2 位为每文本记录尾随额外字节数。
  if (rec0.size() >= 244) extraDataFlags_ = static_cast<uint16_t>((static_cast<uint16_t>(rec0[242]) << 8) | rec0[243]);

  title_ = fullName_.empty() ? "Unknown" : fullName_;

  // ---- EXTH(扩展头, 含作者/封面等元数据)----
  if (exthFlags & 0x40u) {
    const size_t exthPos = 16 + static_cast<size_t>(mobiHeaderLen);
    if (exthPos + 12 <= rec0.size() && rec0[exthPos] == 'E' && rec0[exthPos + 1] == 'X' && rec0[exthPos + 2] == 'T' &&
        rec0[exthPos + 3] == 'H') {
      // 作用: 偏移 exthPos+4 读 EXTH 总长度, exthPos+8 读记录条数(均大端 uint32)。
      const uint32_t exthCount = be32(rec0, exthPos + 8);
      size_t p = exthPos + 12;
      for (uint32_t k = 0; k < exthCount; ++k) {
        if (p + 8 > rec0.size()) break;
        // 作用: 每条 EXTH = 4 字节 type + 4 字节 len(含 8 字节头) + (len-8) 字节数据。
        const uint32_t type = be32(rec0, p);
        const uint32_t len = be32(rec0, p + 4);
        if (len < 8 || p + len > rec0.size()) break;
        const uint8_t* data = rec0.data() + p + 8;
        const uint32_t dataLen = len - 8;
        if (type == 100) {  // author
          std::string a(reinterpret_cast<const char*>(data), dataLen);
          if (!author_.empty()) author_ += ", ";
          author_ += a;
        } else if (type == 105) {  // subject
          subject_.assign(reinterpret_cast<const char*>(data), dataLen);
        } else if (type == 201) {  // cover image record index(大端 uint32, PDB 记录序号)
          coverRecordIndex_ = static_cast<int>(be32(rec0, p + 8));
        }
        // 作用: 移动到下一条; EXTH 每条按 4 字节对齐, 越界则补齐。
        uint32_t recStart = static_cast<uint32_t>(p);
        p = recStart + len;
        if (p & 3u) p = (p + 3u) & ~3u;
      }
    }
  }

  if (encoding_ == 1252 && !author_.empty()) {
    // EXTH 文本字段在 cp1252 编码下同样为 cp1252, 转 UTF-8 以正确写入 OPF。
    std::string utf8;
    cp1252ToUtf8(reinterpret_cast<const uint8_t*>(author_.data()), author_.size(), utf8);
    author_ = utf8;
  }
  return true;
}

void Mobi::palmDocDecompress(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out) {
  // 作用: 按 PalmDOC 字节码逐字节解码; 每个文本记录独立解码(压缩窗口不跨记录)。
  size_t i = 0;
  while (i < srcLen) {
    const uint8_t c = src[i++];
    if (c == 0x00) {
      // 0x00 = 字面量 NUL
      out.push_back(0x00);
    } else if (c <= 0x08) {
      // 0x01..0x08 = 随后复制 c 个字节(字面量)
      uint8_t n = c;
      while (n-- > 0 && i < srcLen) out.push_back(src[i++]);
    } else if (c <= 0x7F) {
      // 0x09..0x7F = 字面量自身
      out.push_back(c);
    } else if (c <= 0xBF) {
      // 0x80..0xBF = 14 位回溯引用(distance = 高 11 位, length = 低 3 位 + 3)
      if (i >= srcLen) break;
      const uint8_t c2 = src[i++];
      const uint32_t distance = ((static_cast<uint32_t>(c) << 8) | c2) >> 3;
      const uint32_t length = (static_cast<uint32_t>(c) & 7u) + 3;
      if (distance == 0 || distance > out.size()) {
        // 越界回退: 理论上不应发生, 跳过该引用以防越界写入。
        continue;
      }
      const size_t startPos = out.size() - distance;
      for (uint32_t k = 0; k < length; ++k) {
        out.push_back(out[startPos + k]);
      }
    } else {
      // 0xC0..0xFF = 一个空格 + (字节清除最高位)
      out.push_back(0x20);
      out.push_back(static_cast<uint8_t>(c ^ 0x80));
    }
  }
}

void Mobi::cp1252ToUtf8(const uint8_t* src, size_t srcLen, std::string& out) {
  // 作用: 逐字节把 Windows-1252 码点转 UTF-8。0x80-0x9F 为 cp1252 特有字符, 其余与 Latin-1 一致。
  static const uint16_t map0x80[32] = {
      0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039,
      0x0152, 0x008D, 0x017D, 0x008F, 0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
      0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178};
  for (size_t i = 0; i < srcLen; ++i) {
    const uint8_t b = src[i];
    uint32_t cp;
    if (b < 0x80) {
      cp = b;
    } else if (b >= 0xA0) {
      cp = b;  // Latin-1 与 Unicode 在 0xA0-0xFF 同值
    } else {
      cp = map0x80[b - 0x80];
    }
    // 作用: 按码点位数编码为 UTF-8(1/2/3 字节)。
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
}

bool Mobi::decompressTextRecord(HalFile& file, int recordIndex, std::vector<uint8_t>& out) {
  // 作用: 本函数需访问 recordOffsets_[recordIndex+1], 故 recordIndex 必须 <= pdbRecordCount_-2; 越界访问会读到垃圾偏移 -> rawLen 巨大 -> OOM。
  if (recordIndex <= 0 || recordIndex + 1 >= pdbRecordCount_) return false;
  // 作用: 本记录原始字节区间 = [recordOffsets_[recordIndex], recordOffsets_[recordIndex+1])。
  const uint32_t start = recordOffsets_[recordIndex];
  const uint32_t end = recordOffsets_[recordIndex + 1];
  const uint32_t rawLen = end - start;
  std::vector<uint8_t> raw(rawLen);
  // 作用: 把读指针移到本记录起点并读入原始(仍压缩)字节。
  file.seekSet(start);
  const int got = static_cast<int>(file.read(raw.data(), rawLen));
  if (got <= 0) return false;
  raw.resize(static_cast<size_t>(got));

  // 作用: 按 extraDataFlags 低 2 位从记录尾部剥除每记录尾随的额外字节(0/1/2/4)。
  size_t extra = 0;
  switch (extraDataFlags_ & 0x03) {
    case 1: extra = 1; break;
    case 2: extra = 2; break;
    case 3: extra = 4; break;
    default: extra = 0; break;
  }
  if (raw.size() > extra) raw.resize(raw.size() - extra);

  if (compression_ == 1) {
    // 无压缩: 原文照搬。
    out.insert(out.end(), raw.begin(), raw.end());
  } else if (compression_ == 2) {
    // PalmDOC 压缩: 调核心解压。
    palmDocDecompress(raw.data(), raw.size(), out);
  } else {
    // 不支持的压缩(HuffDic 等): 返回 false, 由调用方跳过该记录。
    return false;
  }
  return true;
}

bool Mobi::hasHtmlTags(const std::vector<uint8_t>& t) const {
  // 作用: 在前 2KB 内查找 '<' 字符, 若存在则视为 HTML(Mobipocket 内容规范要求符合 XHTML)。
  const size_t n = t.size() < 2048 ? t.size() : 2048;
  for (size_t i = 0; i < n; ++i) {
    if (t[i] == '<') return true;
  }
  return false;
}

std::string Mobi::xmlEscape(const std::string& s) {
  std::string r;
  r.reserve(s.size() + 8);
  for (char ch : s) {
    switch (ch) {
      case '&': r += "&amp;"; break;
      case '<': r += "&lt;"; break;
      case '>': r += "&gt;"; break;
      default: r += ch; break;
    }
  }
  return r;
}

void Mobi::buildXhtml(size_t index, const std::vector<uint8_t>& text, std::string& out) const {
  // 作用: 先把本记录字节按 encoding 统一为 UTF-8 字符串。
  std::string body;
  if (encoding_ == 65001) {
    body.assign(reinterpret_cast<const char*>(text.data()), text.size());
  } else {
    cp1252ToUtf8(text.data(), text.size(), body);
  }

  // 复用 out: clear 保留容量, 不每轮重新分配, 减轻无 PSRAM 堆碎片。
  out.clear();
  out += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
  out += "<html xmlns=\"http://www.w3.org/1999/xhtml\">\n<body>\n";
  if (isHtml_) {
    // HTML 模式: 直接透传(假定内容符合 XHTML, Mobipocket 规范要求)。
    out += body;
  } else {
    // 纯文本模式: 转义 XML 特殊字符, 换行转 <br/>。
    // 直接在 out 上 append, 不另建独立的 escaped 缓冲, 减半每轮峰值、减轻无 PSRAM 堆碎片。
    // 最坏情况全部为 &/</> 各扩 4~5 倍, 故按 body*5 预留容量。
    out.reserve(out.size() + body.size() * 5u + 16u);
    for (char ch : body) {
      switch (ch) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '\n': out += "<br/>\n"; break;
        default: out += ch; break;
      }
    }
  }
  out += "\n</body>\n</html>\n";
  (void)index;  // index 仅用于文件名, 内容本身无需序号
}

std::string Mobi::buildOpf(size_t spineCount) const {
  // 诊断: 进入 OPF 生成时的堆余量。若仍 OOM, 可据此区分是"无 PSRAM 堆耗尽"(freeHeap 偏小)还是逻辑异常(spineCount 异常大)。
  LOG_DBG("MOBI", "buildOpf spineCount=%zu freeHeap=%u titleLen=%zu authorLen=%zu coverBytes=%zu",
          spineCount, esp_get_free_heap_size(), title_.size(), author_.size(), coverBytes_.size());
  std::string opf;
  // 作用: 一次性预留 OPF 估算容量, 避免 std::string 翻倍扩容产生的 2x 瞬时峰值顶破无 PSRAM 堆。
  // 估算: 头/元数据 ~1200B + 每条 manifest(~85B)+spine(~28B) + 各字段长度余量。
  const size_t est = 1200u + spineCount * 120u + title_.size() + author_.size() + coverHref_.size() + 64u;
  opf.reserve(est > 0 ? est : 1u);
  opf += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
  opf += "<package xmlns=\"http://www.w3.org/2007/opf\" version=\"2.0\" unique-identifier=\"bookid\">\n";
  opf += "  <metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">\n";
  opf += "    <dc:title>" + xmlEscape(title_) + "</dc:title>\n";
  opf += "    <dc:creator>" + xmlEscape(author_.empty() ? "Unknown" : author_) + "</dc:creator>\n";
  opf += "    <dc:language>" + xmlEscape(language_) + "</dc:language>\n";
  opf += "    <dc:identifier id=\"bookid\">urn:uuid:mobi-" + uuid_ + "</dc:identifier>\n";
  if (!coverHref_.empty()) {
    // 同时用 EPUB2 的 <meta name="cover"> 与 EPUB3 的 properties="cover-image" 双保险,
    // ContentOpfParser 两种都能识别封面。
    opf += "    <meta name=\"cover\" content=\"cover\"/>\n";
  }
  opf += "  </metadata>\n";
  opf += "  <manifest>\n";
  for (size_t i = 0; i < spineCount; ++i) {
    char name[40];
    char id[16];
    // 作用: 生成相对 content.opf 的 spine href(content_NNN.xhtml)与 cNN 的 item id。
    //   注意: manifest href 必须相对 OPF 所在目录(OEBPS/)。实际 zip 内文件在
    //   OEBPS/content_NNN.xhtml(见 reassemble 主循环 zw.addFile), 故此处只写相对名
    //   content_NNN.xhtml; OPF 解析器(ContentOpfParser.cpp:191)会再拼 baseContentPath(OEBPS/)
    //   得到 OEBPS/content_NNN.xhtml(=真实路径)。
    //   此前误写 "OEBPS/content_NNN.xhtml" 导致解析器拼成 OEBPS/OEBPS/... -> 文件找不到
    //   -> 全部 spine size=0 -> book.bin 建出空书 -> 打不开(MOBI 重组书通病)。
    snprintf(name, sizeof(name), "content_%03zu.xhtml", i);
    snprintf(id, sizeof(id), "c%zu", i);
    opf += "    <item id=\"" + std::string(id) + "\" href=\"" + std::string(name) +
           "\" media-type=\"application/xhtml+xml\"/>\n";
  }
  if (!coverHref_.empty()) {
    const char* mt = "image/jpeg";
    if (coverHref_.find(".png") != std::string::npos) {
      mt = "image/png";
    } else if (coverHref_.find(".gif") != std::string::npos) {
      mt = "image/gif";  // Epub 封面图仅支持 jpg/png 生成 BMP, gif 写入但封面可能不显示
    }
    // 作用: manifest 中封面 href 必须相对 content.opf 目录(OEBPS/)。coverHref_ 本身是
    //   zip 内绝对路径 OEBPS/images/cover.ext(用于 zw.addFile 写盘, 见 reassemble 主循环),
    //   直接写进 href 会被 OPF 解析器(ContentOpfParser.cpp:191)再拼一次 OEBPS/ ->
    //   OEBPS/OEBPS/images/cover.ext 找不到。故此处去掉前导 "OEBPS/" 转成相对路径 images/cover.ext。
    std::string coverHrefRel = coverHref_;
    if (coverHrefRel.compare(0, 6, "OEBPS/") == 0) {
      coverHrefRel = coverHrefRel.substr(6);
    }
    opf += "    <item id=\"cover\" href=\"" + coverHrefRel + "\" media-type=\"" + std::string(mt) +
           "\" properties=\"cover-image\"/>\n";
  }
  opf += "  </manifest>\n";
  opf += "  <spine>\n";
  for (size_t i = 0; i < spineCount; ++i) {
    char id[16];
    snprintf(id, sizeof(id), "c%zu", i);
    opf += "    <itemref idref=\"" + std::string(id) + "\"/>\n";
  }
  opf += "  </spine>\n";
  opf += "</package>\n";
  return opf;
}

bool Mobi::extractCover(HalFile& file) {
  if (coverRecordIndex_ < 0 || coverRecordIndex_ >= pdbRecordCount_) return false;
  // 作用: 封面图记录区间 = [recordOffsets_[coverIndex], recordOffsets_[coverIndex+1])。
  const uint32_t start = recordOffsets_[coverRecordIndex_];
  const uint32_t end = (coverRecordIndex_ + 1 < pdbRecordCount_) ? recordOffsets_[coverRecordIndex_ + 1] : start + 65536u;
  const uint32_t len = end - start;
  std::vector<uint8_t> img(len);
  file.seekSet(start);
  const int got = static_cast<int>(file.read(img.data(), len));
  if (got <= 0) return false;
  img.resize(static_cast<size_t>(got));

  // 作用: 嗅探 magic 判定图片格式, 决定扩展名与 OPF media-type。
  std::string ext;
  if (img.size() >= 3 && img[0] == 0xFF && img[1] == 0xD8 && img[2] == 0xFF) {
    ext = "jpg";
  } else if (img.size() >= 8 && img[0] == 0x89 && img[1] == 'P' && img[2] == 'N' && img[3] == 'G') {
    ext = "png";
  } else if (img.size() >= 3 && img[0] == 'G' && img[1] == 'I' && img[2] == 'F') {
    ext = "gif";  // Epub 封面图仅支持 jpg/png 生成 BMP, gif 仍写入但封面可能不显示
  } else {
    return false;
  }
  coverHref_ = "OEBPS/images/cover." + ext;
  coverBytes_ = std::move(img);
  return true;
}

bool Mobi::load() {
  // 作用: 以只读方式打开 SD 上的 MOBI 文件。
  HalFile file;
  if (!Storage.openFileForRead("MOBI", filepath_.c_str(), file)) {
    LOG_ERR("MOBI", "Cannot open file: %s", filepath_.c_str());
    return false;
  }

  if (!readPdbHeader(file)) {
    LOG_ERR("MOBI", "Failed to read PDB header");
    file.close();
    return false;
  }
  if (!parseRecord0(file)) {
    LOG_ERR("MOBI", "Failed to parse record 0 / BOOKMOBI header");
    file.close();
    return false;
  }

  // 格式支持性校验(仅旧版 MOBI 走后续重组)。
  if (encryptionType_ != 0) {
    LOG_ERR("MOBI", "DRM encrypted MOBI not supported");
    file.close();
    return false;
  }
  if (mobiType_ == 232 || mobiType_ == 248) {
    LOG_ERR("MOBI", "KF8/AZW3 (mobiType=%u) not supported in v1", mobiType_);
    file.close();
    return false;
  }
  if (compression_ != 1 && compression_ != 2) {
    LOG_ERR("MOBI", "Unsupported compression type %u", compression_);
    file.close();
    return false;
  }

  // 作用: 抽取封面图(读指针仍在文件上, 稍后统一写 zip)。
  extractCover(file);

  // 作用: 打开临时 EPUB(stored ZIP)准备写入。
  ZipWriter zw(tempEpubPath_);
  if (!zw.open()) {
    LOG_ERR("MOBI", "Cannot open temp epub for write: %s", tempEpubPath_.c_str());
    file.close();
    return false;
  }
  // 注: zw 若在成功 close() 前被遗弃(本函数任一后续失败分支返回), ZipWriter 析构会先关闭句柄再删除该半截临时文件,
  //     避免残缺 EPUB 残留在 SD 上污染后续复用(见 ZipWriter::~ZipWriter)。

  // 作用: 写 META-INF/container.xml(指向 OEBPS/content.opf)。
  const char* container =
      "<?xml version=\"1.0\"?>\n"
      "<container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">\n"
      "  <rootfiles>\n"
      "    <rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/>\n"
      "  </rootfiles>\n"
      "</container>\n";
  if (!zw.addFile("META-INF/container.xml", reinterpret_cast<const uint8_t*>(container), strlen(container))) {
    file.close();
    return false;
  }

  // 作用: 封面图在提取后立即写盘并释放 coverBytes_, 避免在 200 条正文循环期间长期驻留占用无 PSRAM 堆
  //      (否则到 buildOpf 时堆被切得凑不出连续块, 触发 std::string::append 的 bad_alloc -> abort)。
  if (!coverBytes_.empty() && !coverHref_.empty()) {
    if (!zw.addFile(coverHref_, coverBytes_.data(), coverBytes_.size())) {
      file.close();
      return false;
    }
    std::vector<uint8_t>().swap(coverBytes_);  // 立即释放封面原始字节, 腾出堆空间给正文循环与 OPF 生成
  }

  // 作用: 预分配 ZipWriter 中央目录容量, 避免循环中 emplace_back 翻倍扩容在无 PSRAM 堆上 OOM(崩点 Mobi.cpp:519)。
  zw.reserveEntries(static_cast<size_t>(textRecordCount_) + 8);

  // 逐文本记录解码 -> 包装为 XHTML spine 条目
  std::vector<uint8_t> out;
  out.reserve(recordSize_ ? static_cast<size_t>(recordSize_) * 2 : 8192u);
  std::string xhtml;  // 复用缓冲, 跨迭代保留容量, 降低堆碎片
  size_t totalOut = 0;
  size_t spineIndex = 0;
  bool truncated = false;

  for (uint16_t r = 1; r <= textRecordCount_ && static_cast<int>(r) < pdbRecordCount_; ++r) {
    out.clear();
    if (!decompressTextRecord(file, static_cast<int>(r), out)) {
      // 单条记录解码失败(如不支持的压缩片段)不致命, 跳过以保持其余内容可读。
      LOG_DBG("MOBI", "Skip undecodable text record %u", r);
      continue;
    }
    // 作用: 首次(首条记录)判定内容是否为 HTML, 决定后续转义策略。
    if (r == 1 && !isHtmlDetected_) {
      isHtml_ = hasHtmlTags(out);
      isHtmlDetected_ = true;
    }
    if (truncated) continue;  // 已达 textLength 上限, 后续记录不再加入
    // 作用: 把本记录解压结果截断到全局 textLength 上限(末条记录常含填充)。
    if (totalOut + out.size() > textLength_) {
      const size_t keep = textLength_ - totalOut;
      out.resize(keep);
      truncated = true;
    }
    totalOut += out.size();
    if (out.empty()) continue;

    buildXhtml(spineIndex, out, xhtml);
    char name[40];
    snprintf(name, sizeof(name), "OEBPS/content_%03zu.xhtml", spineIndex);
    if (!zw.addFile(name, reinterpret_cast<const uint8_t*>(xhtml.data()), xhtml.size())) {
      file.close();
      return false;
    }
    ++spineIndex;
  }
  // 作用: 文本记录已全部读取, 关闭 MOBI 文件(封面已在循环前写盘并释放)。
  file.close();

  if (spineIndex == 0) {
    LOG_ERR("MOBI", "No text content extracted from %s", filepath_.c_str());
    return false;
  }

  // 作用: 封面图已在正文循环前写盘并释放(见上文), 此处直接生成 content.opf 并收尾中央目录。
  const std::string opf = buildOpf(spineIndex);
  if (!zw.addFile("OEBPS/content.opf", reinterpret_cast<const uint8_t*>(opf.data()), opf.size())) return false;

  if (!zw.close()) {
    LOG_ERR("MOBI", "Failed to finalize temp epub");
    return false;
  }
  LOG_DBG("MOBI", "Reassembled %s -> %s (%zu spine items)", filepath_.c_str(), tempEpubPath_.c_str(), spineIndex);
  return true;
}
