#include "RecentBooksStore.h"

#include <Epub.h>
#include <FsHelpers.h>
#include <Mobi.h>  // Mobi::tempEpubPathFor: 由 .mobi 路径推导重组临时 EPUB, 复用 Epub 元数据/封面
#include <Pdf.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Xtc.h>

#include <algorithm>
#include <iterator>

void RecentBooksStore::toJson(JsonDocument& doc) const {
  JsonArray arr = doc["books"].to<JsonArray>();
  for (const auto& book : recentBooks) {
    JsonObject obj = arr.add<JsonObject>();
    obj["path"] = book.path;
    obj["title"] = book.title;
    obj["author"] = book.author;
    obj["coverBmpPath"] = book.coverBmpPath;
    obj["progress"] = book.progress;
  }
}

bool RecentBooksStore::fromJson(JsonVariantConst doc) {
  // Tolerate a missing/invalid 'books' key (treat as empty list); only a
  // JSON parse error is fatal. A null JsonArray iterates zero times.
  recentBooks.clear();
  JsonArrayConst arr = doc["books"].as<JsonArrayConst>();
  recentBooks.reserve(std::min(arr.size(), static_cast<size_t>(MAX_RECENT_BOOKS)));
  for (JsonObjectConst obj : arr) {
    if (getCount() >= MAX_RECENT_BOOKS) break;
    RecentBook book;
    book.path = obj["path"] | "";
    book.title = obj["title"] | "";
    book.author = obj["author"] | "";
    book.coverBmpPath = obj["coverBmpPath"] | "";
    book.progress = obj["progress"] | 0;
    recentBooks.push_back(book);
  }

  LOG_DBG("RBS", "Recent books loaded from file (%d entries)", getCount());
  return true;
}

void RecentBooksStore::addBook(const std::string& path, const std::string& title, const std::string& author,
                               const std::string& coverBmpPath) {
  // Drop stale entries first so a new add can't evict a valid book in their stead.
  pruneMissing();

  // Remove existing entry if present
  auto it =
      std::find_if(recentBooks.begin(), recentBooks.end(), [&](const RecentBook& book) { return book.path == path; });
  if (it != recentBooks.end()) {
    recentBooks.erase(it);
  }

  // Add to front
  recentBooks.insert(recentBooks.begin(), {path, title, author, coverBmpPath});

  // Trim to max size
  if (recentBooks.size() > MAX_RECENT_BOOKS) {
    recentBooks.resize(MAX_RECENT_BOOKS);
  }

  saveToFile();
}

void RecentBooksStore::updateBook(const std::string& path, const std::string& title, const std::string& author,
                                  const std::string& coverBmpPath) {
  auto it =
      std::find_if(recentBooks.begin(), recentBooks.end(), [&](const RecentBook& book) { return book.path == path; });
  if (it != recentBooks.end()) {
    RecentBook& book = *it;
    book.title = title;
    book.author = author;
    book.coverBmpPath = coverBmpPath;
    saveToFile();
  }
}

bool RecentBooksStore::removeByPath(const std::string& path) {
  auto it =
      std::find_if(recentBooks.begin(), recentBooks.end(), [&](const RecentBook& book) { return book.path == path; });
  if (it == recentBooks.end()) {
    return false;
  }
  recentBooks.erase(it);
  if (!saveToFile()) {
    LOG_ERR("RBS", "Failed to persist removal of recent book: %s", path.c_str());
  }
  return true;
}

void RecentBooksStore::setProgress(const std::string& path, int progress) {
  // 钳制到合法区间 0-100, 防止阅读器算出的脏值污染首页进度条
  if (progress < 0) progress = 0;
  if (progress > 100) progress = 100;
  auto it =
      std::find_if(recentBooks.begin(), recentBooks.end(), [&](const RecentBook& book) { return book.path == path; });
  if (it == recentBooks.end()) {
    return;  // 该书不在最近列表里(例如从未打开过), 直接跳过
  }
  // 值未变化则不重写 recent.json, 避免高频翻页时的无谓落盘
  if (it->progress == progress) {
    return;
  }
  it->progress = progress;
  if (!saveToFile()) {
    LOG_ERR("RBS", "Failed to persist progress for recent book: %s", path.c_str());
  }
}

void RecentBooksStore::updatePath(const std::string& oldPath, const std::string& newPath,
                                  const std::string& oldCachePath, const std::string& newCachePath) {
  auto it = std::find_if(recentBooks.begin(), recentBooks.end(),
                         [&](const RecentBook& book) { return book.path == oldPath; });
  if (it == recentBooks.end()) {
    return;
  }
  it->path = newPath;
  if (!oldCachePath.empty() && !it->coverBmpPath.empty() && it->coverBmpPath.rfind(oldCachePath, 0) == 0) {
    it->coverBmpPath = newCachePath + it->coverBmpPath.substr(oldCachePath.size());
  }
  saveToFile();
}

bool RecentBooksStore::isMissing(const RecentBook& book) {
  // 【SD 未挂载时的语义】无法判断"书还在不在" → 一律视为【没丢】。
  //   反例(修复前): 开机挂载失败时 Storage.exists() 对每条都返回 false, 于是
  //   HomeActivity::loadRecentBooks()(HomeActivity.cpp:51) 会把全部条目跳过,
  //   首页"继续阅读"在整次开机里空白 —— 用户会误以为记录丢了。
  // 【返回值】true = 确认文件不在 SD 上; false = 存在, 或 SD 未挂载(无法判定, 保守保留)。
  if (!Storage.ready()) return false;
  return !Storage.exists(book.path.c_str());
}

bool RecentBooksStore::pruneMissing() {
  // 【SD 未挂载时不剪枝】此时 isMissing() 拿不到真实存在性, 若照常剪枝会把整份
  //   记录判成"文件没了"全部删除, 并经调用方 saveToFile() 写回空 recent.json
  //   (RecentBooksActivity.cpp:28-30 / RecentBooksPickerActivity.cpp:36-37)——那是真丢数据。
  if (!Storage.ready()) return false;
  const size_t before = recentBooks.size();
  recentBooks.erase(std::remove_if(recentBooks.begin(), recentBooks.end(), &isMissing), recentBooks.end());
  return recentBooks.size() != before;
}

void RecentBooksStore::clear() {
  // 清空内存列表, 再 saveToFile() 把 recent.json 写成空 books 数组。
  recentBooks.clear();
  if (!saveToFile()) {
    LOG_ERR("RBS", "Failed to persist cleared recent books");
  }
}

RecentBook RecentBooksStore::getDataFromBook(std::string path) const {
  std::string lastBookFileName = "";
  const size_t lastSlash = path.find_last_of('/');
  if (lastSlash != std::string::npos) {
    lastBookFileName = path.substr(lastSlash + 1);
  }

  LOG_DBG("RBS", "Loading recent book: %s", path.c_str());

  // If epub, try to load the metadata for title/author and cover.
  // Use buildIfMissing=false to avoid heavy epub loading on boot; getTitle()/getAuthor() may be
  // blank until the book is opened, and entries with missing title are omitted from recent list.
  if (FsHelpers::hasEpubExtension(lastBookFileName)) {
    Epub epub(path, "/.aireader");
    epub.load(false);
    return RecentBook{path, epub.getTitle(), epub.getAuthor(), epub.getThumbBmpPath()};
  } else if (FsHelpers::hasXtcExtension(lastBookFileName)) {
    // Handle XTC file
    Xtc xtc(path, "/.aireader");
    if (xtc.load()) {
      return RecentBook{path, xtc.getTitle(), xtc.getAuthor(), xtc.getThumbBmpPath()};
    }
  } else if (FsHelpers::hasTxtExtension(lastBookFileName) || FsHelpers::hasMarkdownExtension(lastBookFileName)) {
    return RecentBook{path, lastBookFileName, "", ""};
  } else if (FsHelpers::hasPdfExtension(lastBookFileName)) {
    // PDF: load() 只解析 xref/页树(不解码页面), 开机时调用很轻; 标题/作者来自 /Info,
    // 取不到时 Pdf::getTitle() 会回退成文件名。缩略图要等第 0 页被渲染过才存在。
    Pdf pdf(path, "/.aireader");
    if (pdf.load()) {
      return RecentBook{path, pdf.getTitle(), pdf.getAuthor(), pdf.getThumbBmpPath()};
    }
    return RecentBook{path, lastBookFileName, "", ""};
  } else if (FsHelpers::hasMobiExtension(lastBookFileName)) {
    // MOBI: 确保重组临时 EPUB 已生成, 再复用 Epub 取标题/作者/封面缩略图路径。
    Mobi mobi(path, "/.aireader");
    if (!Storage.exists(mobi.getTempEpubPath().c_str())) {
      if (!mobi.load()) {
        return RecentBook{path, "", "", ""};
      }
    }
    Epub epub(mobi.getTempEpubPath(), "/.aireader");
    epub.load(false);
    return RecentBook{path, epub.getTitle(), epub.getAuthor(), epub.getThumbBmpPath()};
  }
  return RecentBook{path, "", "", ""};
}
