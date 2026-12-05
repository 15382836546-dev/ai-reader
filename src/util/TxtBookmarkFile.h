#pragma once
#include <string>
#include <vector>

#include "../TxtBookmarkEntry.h"

// 【作用】TXT 书签的按书持久化。
//
// 【与 EPUB 的关系】复用同一套"存哪"的规则 —— 路径推导走 BookmarkUtil::getBookmarkPath(),
//   即 /.aireader/bookmarks/<扁平化的书路径>.json; 目录创建藏在 writeDocToFile 里。
//   但存的是 TXT 自己的字段(offset / page / summary / percentage), 所以单列一个命名空间,
//   避免和 BookmarkEntry 的 xpath/spine 字段混在一个读写函数里。
//
// 【为什么书与书之间不会串】TXT 与 EPUB 的文件扩展名/路径不同, 扁平化后的文件名必然不同,
//   即便共用同一个 bookmarks 目录也不会互相覆盖。
namespace TxtBookmarkFile {

// 【作用】读取 bookPath 这本书的全部 TXT 书签。
// 【入参】bookPath —— 书的绝对路径(带扩展名, 用于推导书签文件名)。
//       bookmarks —— 输出型引用: 先被 clear(), 再填入读到的条目。读失败时保持为空。
// 【返回值】true = 文件存在且解析成功(列表可能为空); false = 文件缺失/解析失败(列表已清空)。
bool load(const std::string& bookPath, std::vector<TxtBookmarkEntry>& bookmarks);

// 【作用】把书签列表整体覆写回 <书签文件>(自动创建 bookmarks 目录)。
// 【入参】bookPath  —— 书的绝对路径;
//       bookmarks —— 要写入的条目(按调用方给定顺序, 建议先按 offset 升序排好)。
// 【返回值】true = 全部写入成功。
bool save(const std::string& bookPath, const std::vector<TxtBookmarkEntry>& bookmarks);

// 【作用】按 offset 查这条书签在当前列表中的下标。
// 【入参】bookmarks —— 已加载的书签列表; offset —— 目标页起始字节偏移。
// 【返回值】>=0 = 命中下标; -1 = 没有这条书签。
int indexOfOffset(const std::vector<TxtBookmarkEntry>& bookmarks, size_t offset);

// 【作用】把书签列表按 offset 升序排列, 保证书签列表页按"阅读顺序"展示。
// 【入参】bookmarks —— 就地排序的列表。
// 【返回值】无。
void sortByOffset(std::vector<TxtBookmarkEntry>& bookmarks);

}  // namespace TxtBookmarkFile
