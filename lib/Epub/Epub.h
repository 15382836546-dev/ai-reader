#pragma once

#include <Print.h>

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "Epub/BookMetadataCache.h"

class ZipFile;

class Epub {
  // [2026-10-27 fix A] load() 失败分类: 区分"永久损坏(重启无效)"与"瞬时 OOM(重启堆全新或可成功)"。
  // 本项目以 -fno-exceptions 编译, load() 内 new 失败会直接 abort()+硬重启(堆全新), 因此 load()
  // 能*返回 false* 的分支几乎都是结构性解析失败(非法 zip / 缺 content.opf / TOC 解析失败 / 元数据
  // 读取失败), 属永久失败——重启无用。故 load() 默认把 lastLoadError_ 置为 Permanent; 仅当明确探测
  // 到堆临界(未来若改为可降级分配)时才置 OutOfMemory。当前 OutOfMemory 仅作分类占位。
  enum class LoadError { None, OutOfMemory, Permanent };

  // the ncx file (EPUB 2)
  std::string tocNcxItem;
  // the nav file (EPUB 3)
  std::string tocNavItem;
  // where is the EPUBfile?
  std::string filepath;
  // the base path for items in the EPUB file
  std::string contentBasePath;
  // [2026-10-27 fix A] 最近一次 load() 的失败分类(见 LoadError 注释)。
  LoadError lastLoadError_ = LoadError::None;
  // Uniq cache key based on filepath
  std::string cachePath;
  // Spine and TOC cache
  std::unique_ptr<BookMetadataCache> bookMetadataCache;
  // [2026-11-07] 原 cssParser / cssFiles 成员与 discoverCssFilesFromZip/parseCssFiles
  //   已随"书籍 CSS 样式布局"整体移除 —— EPUB 不再解析/装载/缓存任何书内 CSS。

  bool findContentOpfFile(std::string* contentOpfFile) const;
  bool parseContentOpf(BookMetadataCache::BookMetadata& bookMetadata, bool writeSpineEntries = true);
  bool parseTocNcxFile() const;
  bool parseTocNavFile() const;

 public:
  explicit Epub(std::string filepath, const std::string& cacheDir) : filepath(std::move(filepath)) {
    // create a cache key based on the filepath
    cachePath = cacheDir + "/epub_" + std::to_string(std::hash<std::string>{}(this->filepath));
  }
  ~Epub() = default;
  std::string& getBasePath() { return contentBasePath; }

  // [2026-10-27 fix A] load() 失败分类枚举(定义见类顶部): None=成功, OutOfMemory=瞬时, Permanent=永久。
  LoadError lastLoadError() const { return lastLoadError_; }
  const char* lastLoadErrorString() const;
  // [2026-10-27 fix A] 对外暴露"是否因瞬时 OOM 失败"的判定, 避免把私有 enum class LoadError 暴露给调用方。
  // 调用方(ReaderActivity)据返回值决定走"静默重启重开"还是"弹错误并回退"。
  bool lastLoadWasOutOfMemory() const { return lastLoadError_ == LoadError::OutOfMemory; }

  // [2026-11-07] 原 skipLoadingCss 参数已随书籍 CSS 移除删除 —— load 永远不碰 CSS。
  bool load(bool buildIfMissing = true);
  bool clearCache() const;
  void setupCacheDir() const;
  const std::string& getCachePath() const;
  const std::string& getPath() const;
  const std::string& getTitle() const;
  const std::string& getAuthor() const;
  const std::string& getLanguage() const;
  std::string getCoverBmpPath(bool cropped = false) const;
  bool generateCoverBmp(bool cropped = false) const;
  // [2026-11-25 撤回] generateThumbBmp 已随首页真实封面功能整体移除(用户指令"只保留 Logo
  //   占位", 唯一调用方 HomeActivity 后台 worker 已删, 历史实现见 git 提交 e6a334d)。
  //   getThumbBmpPath() 保留: RecentBooksStore / EpubReaderActivity 登记最近书籍时仍用它
  //   生成封面路径模板(首页 loadRecentBooks 会清空内存副本, 仅占位数据流)。
  std::string getThumbBmpPath() const;
  uint8_t* readItemContentsToBytes(const std::string& itemHref, size_t* size = nullptr,
                                   bool trailingNullByte = false) const;
  // [2026-11-07 文本/图片 EPUB 分类] manifest 中 media-type="image/*" 条目数(OPF 解析时统计,
  //   随 book.bin v11 持久化; 未加载时返回 0)。供阅读器区分文本/图片类 EPUB 决定 _prevFb 策略。
  uint16_t getManifestImageCount() const;
  bool readItemContentsToStream(const std::string& itemHref, Print& out, size_t chunkSize,
                                bool allowEarlyStop = false) const;
  // Extract an item to a file on SD. On failure the partial file is removed.
  bool extractItemToFile(const std::string& itemHref, const std::string& destPath) const;
  bool getItemSize(const std::string& itemHref, size_t* size) const;
  BookMetadataCache::SpineEntry getSpineItem(int spineIndex) const;
  BookMetadataCache::TocEntry getTocItem(int tocIndex) const;
  int getSpineItemsCount() const;
  int getTocItemsCount() const;
  int getSpineIndexForTocIndex(int tocIndex) const;
  int getTocIndexForSpineIndex(int spineIndex) const;
  size_t getCumulativeSpineItemSize(int spineIndex) const;
  int getSpineIndexForTextReference() const;

  size_t getBookSize() const;
  float calculateProgress(int currentSpineIndex, float currentSpineRead) const;
  int resolveHrefToSpineIndex(const std::string& href) const;
};
