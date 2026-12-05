#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "HalStorage.h"

// 引入头文件及其提供的【宏/类型/函数】
// HalStorage.h -> HalFile / Storage::openFileForWrite / HalFile::write / HalFile::close
//               (将重组的临时 EPUB 写入 SD 卡 /.aireader/)

// 【作用】最小 ZIP 写器: 仅生成 stored(不压缩)条目的容器, 供把 MOBI 重组为临时 EPUB 使用。
//        项目 miniz 的 archive/deflate 写层已被编译排除(见 lib/miniz/src/MinizConfig.h),
//        故手写此最小实现。每条目均计算 CRC32, 以兼容 Epub 读取侧的校验。
// 【注意】ZIP 容器内所有多字节整数字段均为小端(LE)。
class ZipWriter {
 public:
  explicit ZipWriter(const std::string& path) : path_(path) {}
  // 【作用】析构: 若文件仍处于打开状态(即成功 close() 前被遗弃, 如生成中途失败/异常返回),
  //        先关闭句柄再删除该半截文件 —— 避免留下"无中央目录/EOCD"或"缺 content.opf"的残缺 EPUB
  //        残留在 SD 上, 否则下次 loadMobi 复用缓存时会读到它而永久打不开。
  //        (显式 close() 成功会把 open_ 置 false, 此处即不再删除, 保留成品。)
  ~ZipWriter() {
    if (open_) {
      file_.close();
      Storage.remove(path_.c_str());
    }
  }

  // 【作用】以截断方式打开目标 zip 文件, 准备写入。
  // 【入参】无(路径由构造器给定)。
  // 【返回值】true=成功打开可写文件。
  bool open();

  // 【作用】追加一个 stored 文件条目(本地文件头 + 原始数据), 并把中央目录元数据(CRC32/偏移/大小)记入内存。
  // 【入参】name=zip 内相对路径(如 "OEBPS/content.xhtml"); data/size=条目内容指针与字节数。
  // 【返回值】true=成功写入。
  bool addFile(const std::string& name, const uint8_t* data, size_t size);

  // 【作用】写中央目录 + EOCD 并关闭文件。必须在所有 addFile 之后调用。
  // 【返回值】true=成功。
  bool close();

  // 【作用】预先为中央目录 entries_ 预留容量, 避免 addFile 过程中 vector 翻倍扩容在无 PSRAM 设备上
  //        拿不到连续块而 OOM(实测崩在 Mobi::load 行 519 的 emplace_back)。
  // 【入参】n=预计条目数(容器 + 封面 + 每条正文 xhtml + opf)。
  void reserveEntries(size_t n) { entries_.reserve(n); }

 private:
  struct Entry {
    std::string name;
    uint32_t crc;
    uint32_t size;        // stored 模式: compressed == uncompressed
    uint32_t localOffset; // 该条目本地文件头在文件中的偏移
  };

  // 【作用】表驱动 CRC32(IEEE 802.3 多项式 0xEDB88320)。
  // 【入参】data/size=待校验字节区间。
  // 【返回值】CRC32 校验值(已含初始 0xFFFFFFFF 与最终异或)。
  static uint32_t crc32(const uint8_t* data, size_t size);

  std::string path_;
  HalFile file_;
  bool open_ = false;
  std::vector<Entry> entries_;
};
