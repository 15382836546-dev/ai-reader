#pragma once
#include <functional>
#include <string>
#include <vector>

#include "TxtBookmarkEntry.h"
#include "activities/Activity.h"
#include "components/OptionPopup.h"
#include "util/ButtonNavigator.h"

// TxtReaderBookmarksActivity —— TXT 阅读器的书签列表页
//
// 【与 EPUB 书签页的关系】交互范式(选中项高亮 / Confirm 跳转 / 长按删除 / 滑动翻页)复用
//   EpubReaderBookmarksActivity; 但数据走 TXT 自己的 TxtBookmarkFile(而非 BookmarkFile),
//   且条目定位以"字节偏移 offset"为锚(书目改字号/行距后仍能跳原处)。
//
// 【跳转回传】选中某书签后, 把该条 offset 用父阅读器传入的 pageLocator 反查成 0-based 页码,
//   以 PageResult{page+1}(1-based) 回传, 由 TxtReaderActivity 直接跳到该页。
//   [2026-10-26 索引 SD 驻留] 原持父阅读器 pageOffsets 的 const 引用做二分反查; 大书索引驻留 SD 后
//   pageOffsets 为空, 故改持 std::function 回调(内部转调父阅读器 pageIndexForOffset, RAM/SD 两态通吃)。
//   子活动压栈期间父阅读器存活(栈式生命周期), 回调捕获的 this 稳定。
class TxtReaderBookmarksActivity final : public Activity {
  std::string bookPath;
  // offset(字节) -> 0-based 页码 反查回调, 由父阅读器注入(内部统一走 pageIndexForOffset)
  std::function<int(size_t)> pageLocator;
  ButtonNavigator buttonNavigator;
  int selectorIndex = 0;
  std::vector<TxtBookmarkEntry> bookmarks;
  bool confirmingDelete = false;
  // [2026-11-23 迭代18] 删除经弹窗 Confirm【按下】确认后, 同一次按压的【释放】会泄漏成
  //   wasReleased(Confirm) → 误触发 openBookmark() 跳到相邻书签页(与 EPUB 书签页同源问题)。
  //   置位后由 loop() 顶部吞掉下一次 Confirm 释放沿。
  // [2026-11-23 迭代21 扩展] 弹窗的【任意】关闭路径统一吞掉关闭键的释放沿(Back 取消的释放
  //   会误触发退出书签页; Confirm 取消的释放会误触发打开书签)。带 2s 超时兜底。
  bool swallowNextConfirmRelease_ = false;
  bool swallowNextBackRelease_ = false;
  uint32_t swallowStartMs_ = 0;  // 吞没窗口起点(超时兜底, 防释放沿丢失导致列表假死)
  OptionPopup confirmPopup;

 public:
  explicit TxtReaderBookmarksActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                     const std::string& bookPath,
                                     std::function<int(size_t)> pageLocatorFn)
      : Activity("TxtReaderBookmarks", renderer, mappedInput),
        bookPath(bookPath),
        pageLocator(std::move(pageLocatorFn)) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  // 计算保留按钮提示所需的底部留白高度(随方向变化)
  int getGutterBottom(const GfxRenderer& renderer);
  // 计算书签列表可用高度(随方向变化)
  int getListHeight(const GfxRenderer& renderer);

  // 把书签的字节偏移反查成 0-based 页码: 找最大的 i 使 pageOffsets[i] <= offset。
  int pageIndexForOffset(size_t offset) const;
  // 删除当前选中书签并持久化
  void deleteSelectedBookmark();
};
