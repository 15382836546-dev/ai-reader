#pragma once
#include <Epub.h>

#include <memory>

#include "../../BookmarkEntry.h"
#include "../Activity.h"
#include "components/OptionPopup.h"
#include "util/ButtonNavigator.h"

class EpubReaderBookmarksActivity final : public Activity {
  std::shared_ptr<Epub> epub;
  std::string epubPath;
  ButtonNavigator buttonNavigator;
  int selectorIndex = 0;
  std::vector<BookmarkEntry> bookmarks;
  bool confirmingDelete = false;
  // [2026-11-23 迭代18] 删除经弹窗 Confirm【按下】确认后, 同一次按压的【释放】会泄漏成
  //   wasReleased(Confirm) → 误触发 openBookmark() 跳到相邻书签页(用户报告"删除后自动
  //   跳到前一/后一书签页")。置位后由 loop() 顶部吞掉下一次 Confirm 释放沿。
  // [2026-11-23 迭代21 扩展] 弹窗的【任意】关闭路径(Confirm 确认删除 / Confirm 确认取消 /
  //   Back 取消 / 触摸)都在 loop() 顶部统一吞掉关闭键的释放沿: Back 释放会误触发退出书签页
  //   (用户报告"取消删除后回到阅读页"), Confirm 释放会误触发打开书签。带 2s 超时兜底。
  bool swallowNextConfirmRelease_ = false;
  bool swallowNextBackRelease_ = false;
  uint32_t swallowStartMs_ = 0;  // 吞没窗口起点(超时兜底, 防释放沿丢失导致列表假死)
  OptionPopup confirmPopup;

 public:
  explicit EpubReaderBookmarksActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                       const std::shared_ptr<Epub>& epub, const std::string& epubPath)
      : Activity("EpubReaderBookmarks", renderer, mappedInput), epub(epub), epubPath(epubPath) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  // Calculate the vertical space to reserve for button hints based on orientation
  int getGutterBottom(const GfxRenderer& renderer);

  // Calculate the height available for the bookmark list based on orientation
  int getListHeight(const GfxRenderer& renderer);

  // Delete the currently selected bookmark and persist the list
  void deleteSelectedBookmark();
};
