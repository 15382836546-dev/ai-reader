#pragma once

#include <BufferedFile.h>
#include <HalStorage.h>

#include <algorithm>
#include <deque>
#include <memory>
#include <string>

class BookMetadataCache {
 public:
  struct BookMetadata {
    std::string title;
    std::string author;
    std::string language;
    std::string coverItemHref;
    std::string textReferenceHref;
    // [2026-11-07 文本/图片 EPUB 分类] manifest 中 image/* 条目数(ContentOpfParser 统计)。
    //   持久化到 book.bin(缓存版本 v11 起), 供阅读器区分文本/图片类 EPUB 决定 _prevFb 策略。
    uint16_t manifestImageCount = 0;
  };

  struct SpineEntry {
    std::string href;
    uint32_t cumulativeSize;
    int16_t tocIndex;

    SpineEntry() : cumulativeSize(0), tocIndex(-1) {}
    SpineEntry(std::string href, const uint32_t cumulativeSize, const int16_t tocIndex)
        : href(std::move(href)), cumulativeSize(cumulativeSize), tocIndex(tocIndex) {}
  };

  struct TocEntry {
    std::string title;
    std::string href;
    std::string anchor;
    uint8_t level;
    int16_t spineIndex;

    TocEntry() : level(0), spineIndex(-1) {}
    TocEntry(std::string title, std::string href, std::string anchor, const uint8_t level, const int16_t spineIndex)
        : title(std::move(title)),
          href(std::move(href)),
          anchor(std::move(anchor)),
          level(level),
          spineIndex(spineIndex) {}
  };

 private:
  std::string cachePath;
  uint32_t lutOffset;
  uint16_t spineCount;
  uint16_t tocCount;
  bool loaded;
  bool buildMode;

  HalFile bookFile;
  // Temp file handles during build
  HalFile spineFile;
  HalFile tocFile;
  // Buffers the per-entry tmp-file writes during the OPF/TOC passes: those
  // writes interleave with zip-inflate SD reads, and unbuffered they thrash
  // SdFat's shared sector cache (one 512B transaction per 4-byte pod). One
  // wrapper serves whichever pass is active (spine, then toc).
  std::unique_ptr<serialization::BufferedFileWriter> passOut;

  // Index for fast href→spineIndex lookup (used only for large EPUBs)
  struct SpineHrefIndexEntry {
    uint64_t hrefHash;  // FNV-1a 64-bit hash
    uint16_t hrefLen;   // length for collision reduction
    int16_t spineIndex;
  };
  std::deque<SpineHrefIndexEntry> spineHrefIndex;
  bool useSpineHrefIndex = false;

  // [2026-09-16 TWDT 修复] 400 → 64: 300-spine 的书(如 Harry Potter)曾落在逐条
  // getInflatedFileSize 路径——每条 spine 全扫一次 ZIP central directory(SD seek
  // 风暴), buildBookBin 跑 11s+ 无任何喂狗点, loopTask TWDT abort。
  // batch 路径(fillUncompressedSizes) 只扫一次 central directory; 内存开销为
  // spineCount × ~16B(SizeTarget) + spineCount × 4B(sizes) + sort, 64 条起批
  // (约 1.3KB)完全安全。原 OOM 顾虑针对 loadAllFileStatSlims(整目录载入内存),
  // 与 batch 无关。beginTocPass 的 spineHrefIndex(12B/条)同理只增快不增险。
  static constexpr uint16_t LARGE_SPINE_THRESHOLD = 64;

  // FNV-1a 64-bit hash function
  static uint64_t fnvHash64(const std::string& s) {
    uint64_t hash = 14695981039346656037ull;
    for (char c : s) {
      hash ^= static_cast<uint8_t>(c);
      hash *= 1099511628211ull;
    }
    return hash;
  }

  uint32_t writeSpineEntry(HalFile& file, const SpineEntry& entry) const;
  uint32_t writeTocEntry(HalFile& file, const TocEntry& entry) const;
  SpineEntry readSpineEntry(HalFile& file) const;
  TocEntry readTocEntry(HalFile& file) const;

 public:
  BookMetadata coreMetadata;

  explicit BookMetadataCache(std::string cachePath)
      : cachePath(std::move(cachePath)), lutOffset(0), spineCount(0), tocCount(0), loaded(false), buildMode(false) {}
  ~BookMetadataCache() = default;

  // Building phase (stream to disk immediately)
  bool beginWrite();
  bool beginContentOpfPass();
  void createSpineEntry(const std::string& href);
  bool endContentOpfPass();
  bool beginTocPass();
  void createTocEntry(const std::string& title, const std::string& href, const std::string& anchor, uint8_t level);
  bool endTocPass();

  // [2026-09-16] Fallback for books whose parsed TOC is empty/missing (e.g. a
  // calibre-generated single "Start"): synthesize one TOC entry per spine section
  // (titlePrefix + 1-based index) so every section stays reachable from Select
  // Chapter. Skips the first `skipCount` spine sections (e.g. a "Start"/cover entry
  // already supplied by the real TOC). No-op unless in build mode with the toc/spine
  // temp files open. href mirrors the stored spine href so buildBookBin's
  // spineIndex->tocIndex mapping resolves without re-scanning.
  void synthesizeSpineTocEntries(uint16_t skipCount, const std::string& titlePrefix);
  bool endWrite();
  bool cleanupTmpFiles() const;

  // Post-processing to update mappings and sizes
  bool buildBookBin(const std::string& epubPath, const BookMetadata& metadata);

  // Reading phase (read mode)
  bool load();
  SpineEntry getSpineEntry(int index);
  TocEntry getTocEntry(int index);
  int getSpineCount() const { return spineCount; }
  int getTocCount() const { return tocCount; }
  bool isLoaded() const { return loaded; }

  // True iff book.bin exists AND carries the current cache version, so Epub::load
  // can serve it from cache without a rebuild. Callers use this to decide whether
  // to show the "indexing" popup and lend the framebuffer for the rebuild: a
  // stale-version file (e.g. 0x82 after a format bump) is NOT cached and DOES
  // need a rebuild, whereas the old "file exists?" test treated it as cached and
  // skipped both the popup and the loan -- which then made the rebuild fail
  // because content.opf (often > 8 KiB on large books) needs the loaned-framebuffer
  // 32 KiB inflate window that only the rebuild path can supply on this low-heap part.
  static bool isCacheCurrent(const std::string& cachePath);
};
