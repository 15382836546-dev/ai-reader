// TxtBookmarkFile.cpp —— TXT 书签的按书持久化(读写 JSON)。
//
// 本文件引入的头文件及其提供的【宏 / 类型 / 函数】:
//   "TxtBookmarkFile.h"      —— 本模块声明(load/save/indexOfOffset/sortByOffset) 与 TxtBookmarkEntry
//   <ArduinoJson.h>          —— JsonDocument / JsonArray / JsonObject: 书签文件的 JSON 读写
//   <HalStorage.h>           —— Storage.mkdir(): 确保 /.aireader/bookmarks/ 目录存在
//   <Logging.h>              —— LOG_DBG / LOG_INF / LOG_ERR(日志宏只有 ERR/INF/DBG, 无 WRN)
//   <PersistableStore.h>     —— PersistableStoreBase::readDocFromFile / writeDocToFile:
//                               工程统一的"单个 JSON 文档 ↔ 文件"读写入口(解析器只实例化一份)
//   <algorithm>              —— std::sort: 书签按 offset 排序
//   "BookmarkUtil.h"         —— BookmarkUtil::getBookmarksDir(); BookmarkUtil::getBookmarkPath():
//                               复用 EPUB 那套路径推导, 保证两类书签落在同一目录、命名规则一致
//
// 【存储格式】(/.aireader/bookmarks/<扁平化书路径>.json)
//   { "bookmarks": [ { "off": <页码起始字节偏移>, "page": <0-based 页码>,
//                      "summary": "<该页开头 1~2 行>", "pct": <0.0~1.0 进度> }, ... ] }
//   键名用短名(off/page/pct), 与 EPUB 书签的 si/pc/pp 风格保持一致, 省 SD 空间。

#include "TxtBookmarkFile.h"

#include <ArduinoJson.h>
#include <HalStorage.h>
#include <Logging.h>
#include <PersistableStore.h>

#include <algorithm>

#include "BookmarkUtil.h"

namespace {
constexpr const char* kTag = "TBK";  // 日志 TAG
}  // namespace

// 【作用】读取某本书的全部 TXT 书签, 并按阅读顺序(offset 升序)返回。
// 【入参】bookPath  —— 书的绝对路径(据此推导书签文件名);
//       bookmarks —— 输出型引用: 先 clear() 再填充; 读失败时保持为空。
// 【返回值】true = 文件存在且解析成功(列表可能为空); false = 文件缺失/解析失败(列表已清空)。
bool TxtBookmarkFile::load(const std::string& bookPath, std::vector<TxtBookmarkEntry>& bookmarks) {
  bookmarks.clear();

  const std::string path = BookmarkUtil::getBookmarkPath(bookPath);
  JsonDocument doc;
  // 作用: PersistableStoreBase::readDocFromFile(path, doc) -> bool
  //   把 JSON 文件读进 doc; 文件不存在 / 解析失败返回 false。解析器只在 PersistableStore.cpp
  //   里实例化一份, 避免每个调用方各拖一份 ArduinoJson 序列化代码进 flash。
  if (!PersistableStoreBase::readDocFromFile(path.c_str(), doc)) {
    return false;
  }

  // 作用: doc["bookmarks"].as<JsonArray>() —— 取 bookmarks 数组视图(缺失时得到空数组视图)。
  JsonArray arr = doc["bookmarks"].as<JsonArray>();
  bookmarks.reserve(arr.size());
  for (JsonObject obj : arr) {
    TxtBookmarkEntry entry;
    // 作用: obj["key"] | default —— 读取该键, 缺失/类型不符时回落到默认值。
    entry.offset = static_cast<size_t>(obj["off"] | static_cast<uint32_t>(0));
    entry.page = obj["page"] | 0;
    entry.summary = obj["summary"] | "";
    entry.percentage = obj["pct"] | 0.0f;
    bookmarks.push_back(std::move(entry));
  }

  sortByOffset(bookmarks);  // 存档可能被外部编辑过, 统一按阅读顺序返回
  LOG_DBG(kTag, "Loaded %u TXT bookmarks", static_cast<unsigned>(bookmarks.size()));
  return true;
}

// 【作用】把书签列表整体覆写回该书对应的 JSON 文件(目录不存在时自动创建)。
// 【入参】bookPath  —— 书的绝对路径;
//       bookmarks —— 待写入的条目(按给定顺序落盘, 建议事先 sortByOffset)。
// 【返回值】true = 写入成功; false = 写失败(调用方应据此提示用户)。
bool TxtBookmarkFile::save(const std::string& bookPath, const std::vector<TxtBookmarkEntry>& bookmarks) {
  JsonDocument doc;
  // 作用: doc["bookmarks"].to<JsonArray>() —— 在文档里建出(或取出)bookmarks 数组。
  JsonArray arr = doc["bookmarks"].to<JsonArray>();
  for (const auto& bookmark : bookmarks) {
    // 作用: arr.add<JsonObject>() —— 往数组里追加一个空对象并返回其引用。
    JsonObject obj = arr.add<JsonObject>();
    // size_t 显式收窄成 uint32_t: 偏移即 SD 文件大小上限(TXT 不可能超过 4GB),
    //   固定成 32 位可让 JSON 里始终是整数, 不会因平台 size_t 宽度不同而写成浮点。
    obj["off"] = static_cast<uint32_t>(bookmark.offset);
    obj["page"] = bookmark.page;
    obj["summary"] = bookmark.summary;
    obj["pct"] = bookmark.percentage;
  }

  // 作用: Storage.mkdir(dir) —— 创建书签目录(已存在时按成功处理)。
  //   注: writeDocToFile 自己会确保 /.aireader 根目录存在, 但 bookmarks 子目录归本模块管。
  Storage.mkdir(BookmarkUtil::getBookmarksDir().c_str());
  const std::string path = BookmarkUtil::getBookmarkPath(bookPath);
  // 作用: PersistableStoreBase::writeDocToFile(path, doc) -> bool —— 序列化并写文件(原子替换)。
  return PersistableStoreBase::writeDocToFile(path.c_str(), doc);
}

// 【作用】按字节偏移查书签下标 —— 用于"这一页是不是已经加过书签"的判定。
// 【入参】bookmarks —— 已加载的书签列表; offset —— 目标页的起始字节偏移。
// 【返回值】>=0 = 命中下标; -1 = 无此书签。
int TxtBookmarkFile::indexOfOffset(const std::vector<TxtBookmarkEntry>& bookmarks, size_t offset) {
  for (size_t i = 0; i < bookmarks.size(); ++i) {
    if (bookmarks[i].offset == offset) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

// 【作用】把书签列表按 offset 升序就地排序, 让书签列表页按"阅读顺序"展示。
// 【入参】bookmarks —— 就地排序的列表。
// 【返回值】无。
void TxtBookmarkFile::sortByOffset(std::vector<TxtBookmarkEntry>& bookmarks) {
  // 作用: std::sort(begin, end, cmp) —— 按 offset 升序; 比较函数用 < 保证严格弱序。
  std::sort(bookmarks.begin(), bookmarks.end(),
            [](const TxtBookmarkEntry& a, const TxtBookmarkEntry& b) { return a.offset < b.offset; });
}
