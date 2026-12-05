#pragma once

#include <cstdint>
#include <functional>  // std::hash(由路径推导临时 EPUB / uuid 的稳定哈希)
#include <string>
#include <vector>

#include "HalStorage.h"
#include "ZipWriter.h"

// 引入头文件及其提供的【宏/类型/函数】
// HalStorage.h -> HalFile / Storage::openFileForRead / Storage::openFileForWrite / Storage::exists
//               (读原始 MOBI 字节、把重组的临时 EPUB 写到 SD)
// ZipWriter.h  -> ZipWriter(最小 stored ZIP 写器, 仅生成不压缩条目, 供写临时 EPUB)
// cstdint      -> uint8_t / uint16_t / uint32_t 等定宽整数类型
// string       -> std::string(字段与 XHTML 文档容器)
// vector       -> std::vector(偏移表 / 解压缓冲 / 封面字节)

// 【作用】旧版 MOBI(含 PalmDOC 压缩, mobiType=2)解析器。
//        解析 PalmDB 容器 + BOOKMOBI 头 + PalmDOC 解压 + EXTH 元数据 + 封面图记录,
//        把正文重组为一个最小 EPUB(ZIP / stored 模式)写到 SD(/.aireader/mobi_<hash>.epub),
//        之后交由现有 EpubReaderActivity 全复用渲染管线。
// 【格式边界 / v1 不支持】
//        - KF8 / AZW3(mobiType=232 / 248): 结构不同, 暂不支持。
//        - HuffDic 压缩(compression=17480): 需内嵌字典, 暂不支持。
//        - DRM(encryptionType≠0): 无法解密, 直接拒绝。
//        其余旧版 MOBI(无压缩=1 / PalmDOC=2)均可重组。
class Mobi {
 public:
  // 【作用】构造解析器; 同时按 mobi 文件路径哈希推导出重组临时 EPUB 的稳定路径。
  // 【入参】filepath=SD 上的 .mobi 文件路径; cacheDir=缓存根(默认 "/.aireader")。
  Mobi(std::string filepath, const std::string& cacheDir);

  // 【作用】解析 MOBI 并把内容写成临时 EPUB。
  //        调用方通常先判临时 EPUB 是否已存在: 存在则视为已就绪, 不必再调本函数。
  // 【返回值】true=解析/写出成功(或临时文件已就绪), false=格式不支持或 IO 失败。
  bool load();

  // 【作用】返回重组后的临时 EPUB 路径(供 ReaderActivity 构造 Epub 对象复用渲染)。
  // 【返回值】const std::string& 路径引用(如 "/.aireader/mobi_1234567890.epub")。
  const std::string& getTempEpubPath() const { return tempEpubPath_; }

  // 【作用】给定 mobi 路径与缓存根, 计算其对应的临时 EPUB 路径(与构造器一致)。
  //        BookCacheUtils 清理缓存时复用, 避免重复哈希逻辑。
  // 【返回值】std::string 临时 EPUB 路径。
  static std::string tempEpubPathFor(const std::string& mobiPath, const std::string& cacheDir);

 private:
  // 【作用】读 PDB 头 + 记录偏移表到内存, 填充 recordOffsets_ 与 pdbRecordCount_。
  // 【入参】file=已打开的 MOBI 文件(读指针将被 seek 到 0)。
  // 【返回值】true=读取并解析成功。
  bool readPdbHeader(HalFile& file);

  // 【作用】读 record 0, 解析 BOOKMOBI / PalmDOC / MOBI / EXTH 头, 填充各类元字段。
  // 【入参】file=已打开的 MOBI 文件(读指针将被 seek 到 record 0 起点)。
  // 【返回值】true=record 0 结构可读且 magic "MOBI" 校验通过。
  bool parseRecord0(HalFile& file);

  // 【作用】解压单个文本记录(PalmDOC 或 明文)并追加到 out。
  // 【入参】file=已打开的 MOBI 文件; recordIndex=PDB 记录序号(文本记录为 1..textRecordCount_);
  //        out=解压结果累加缓冲。
  // 【返回值】true=成功解码该记录(压缩类型不支持返回 false, 由调用方跳过)。
  bool decompressTextRecord(HalFile& file, int recordIndex, std::vector<uint8_t>& out);

  // 【作用】把一段解压后的文本字节(encoding 已统一为 UTF-8)包装成一个 XHTML spine 文档, 写入复用的 out 缓冲。
  // 【入参】index=spine 序号(用于生成文件名 content_NNN.xhtml); text=本记录解压文本;
  //        out=复用的 XHTML 缓冲(跨循环迭代保留容量, 避免每轮新建/释放造成无 PSRAM 堆碎片)。
  void buildXhtml(size_t index, const std::vector<uint8_t>& text, std::string& out) const;

  // 【作用】生成 content.opf(元数据 + manifest + spine), 引用所有 content_NNN.xhtml 与封面。
  // 【入参】spineCount=已生成的 XHTML 文档数量。
  // 【返回值】std::string OPF 文档内容。
  std::string buildOpf(size_t spineCount) const;

  // 【作用】抽取封面图记录(EXTH 201 指定的 PDB 记录)到 coverBytes_, 并设置 coverHref_。
  // 【入参】file=已打开的 MOBI 文件。
  // 【返回值】true=成功读取到可识别格式的封面图字节。
  bool extractCover(HalFile& file);

  // 【作用】检测文本是否含 HTML 标签(决定纯文本是否需要转义 + 换行转 <br/>)。
  // 【入参】t=首条解压文本字节。
  // 【返回值】true=含 '<' 字符(按 HTML 透传), false=纯文本。
  bool hasHtmlTags(const std::vector<uint8_t>& t) const;

  // 【作用】把 XML 特殊字符(& < >)转义, 供写入 OPF 的标题/作者等文本字段。
  // 【入参】s=原始文本。
  // 【返回值】std::string 转义后的安全文本。
  static std::string xmlEscape(const std::string& s);

  // PalmDOC 单记录解压核心(权威定义见 mobileread / calibre)。
  // 【入参】src/srcLen=本记录原始(压缩)字节; out=解压结果追加缓冲。
  static void palmDocDecompress(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out);

  // cp1252 -> UTF-8 转换(encoding==1252 时使用, 把 Windows-1252 码点编码为 UTF-8)。
  // 【入参】src/srcLen=cp1252 字节; out=UTF-8 结果追加缓冲。
  static void cp1252ToUtf8(const uint8_t* src, size_t srcLen, std::string& out);

  std::string filepath_;        // 原始 .mobi 路径
  std::string tempEpubPath_;    // 重组临时 EPUB 路径(由 ctor 计算)
  std::string uuid_;            // 基于路径哈希的稳定标识符(写入 OPF identifier)

  std::vector<uint32_t> recordOffsets_;  // 每个 PDB 记录的绝对文件偏移
  int pdbRecordCount_ = 0;               // PDB 记录总数

  // record 0(BOOKMOBI)解析结果
  uint16_t compression_ = 0;       // 1=无压缩, 2=PalmDOC, 17480=HuffDic(不支持)
  uint32_t textLength_ = 0;        // 解压后全文总长度(字节)
  uint16_t textRecordCount_ = 0;   // PalmDOC 头声明的文本记录数
  uint16_t recordSize_ = 0;        // 单条文本记录解压后最大字节(通常 4096)
  uint16_t encryptionType_ = 0;    // 0=无加密, 非 0=DRM
  uint32_t mobiType_ = 0;          // 2=旧版书, 232/248=KF8(不支持)
  uint32_t encoding_ = 0;          // 1252=cp1252, 65001=UTF-8
  uint32_t firstNonBook_ = 0;      // 首个非正文记录序号(图片/字体等)
  uint16_t extraDataFlags_ = 0;    // 低 2 位: 每文本记录尾随额外字节数(0/1/2/4)
  std::string fullName_;           // record 0 内联的书名
  std::string author_;             // EXTH 100 作者
  std::string subject_;            // EXTH 105 主题
  int coverRecordIndex_ = -1;      // EXTH 201 封面图 PDB 记录序号, -1=无
  std::string coverHref_;          // 写入临时 EPUB 后的封面 item href(如 OEBPS/images/cover.jpg)
  std::vector<uint8_t> coverBytes_;  // 封面图原始字节(抽取后暂存, 统一写 zip)

  bool isHtml_ = true;            // 文本含 HTML 标签(决定转义策略)
  bool isHtmlDetected_ = false;   // 是否已根据首记录判定 isHtml_
  std::string title_;             // OPF 书名(取 fullName_)
  std::string language_ = "en";    // OPF 语言(默认 en, record 0 未含时)
};
