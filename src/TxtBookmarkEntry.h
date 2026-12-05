#pragma once
#include <cstddef>
#include <string>

// 【作用】TXT 书签条目 —— 一条"页位置"的持久化记录。
//
// 【为什么不直接沿用 BookmarkEntry】src/BookmarkEntry.h 的 BookmarkEntry 是给 EPUB 用的:
//   它靠 xpath(章节内 XPath 定位串) + computedSpineIndex(书脊序号) 才能还原位置。
//   TXT 没有 spine / xpath 概念, 套过去这两个字段永远是空的, 反而要靠调用方"记得别用"。
//   所以 TXT 用自己的一份结构, 字段语义与实现一一对应。
struct TxtBookmarkEntry {
  // 【主定位键】该页在源文件中的起始字节偏移(= 添加时 pageOffsets[currentPage])。
  //   为什么不只用页码: TXT 的分页是【按当前字体/屏幕边距/行距现场排版算出来的】——
  //   这些设置一改, initializeReader() 会整本重新分页, totalPages 与"第 N 页"的内容
  //   全都变了。字节偏移是源文件里的绝对位置, 与排版无关, 所以改字号/行距后照样能跳回原处。
  size_t offset = 0;
  // 添加时的页码(0-based)。仅两用: 书签列表里显示"第 N 页"; 以及偏移反查失败时的兜底定位。
  int page = 0;
  // 该页开头 1~2 行文字, 供书签列表辨识内容。已按 BookmarkUtil::sanitizeBookmarkSummary
  // 清洗(折叠空白 / 去换行 / 去首尾空白)并截到 72 字节。
  std::string summary;
  // 全书进度百分比(0.0 ~ 1.0)。与 EPUB 书签的同名字段语义一致, 便于将来统一处理。
  float percentage = 0.0f;
};
