#pragma once
#include <Epub.h>
#include <Epub/FootnoteEntry.h>
#include <Epub/Section.h>

#include <atomic>
#include <optional>

#include "BookmarkEntry.h"
#include "EndOfBookOptions.h"
#include "EpubReaderMenuActivity.h"
#include "ProgressMapper.h"
#include "activities/Activity.h"

class EpubReaderActivity final : public Activity {
  std::shared_ptr<Epub> epub;
  std::unique_ptr<Section> section = nullptr;
  int currentSpineIndex = 0;
  int nextPageNumber = 0;
  std::optional<uint16_t> pendingPageJump;
  // Set when navigating to a footnote href with a fragment (e.g. #note1).
  // Cleared on the next render after the new section loads and resolves it to a page.
  std::string pendingAnchor;
  int pagesUntilFullRefresh = 0;
  // Image pages use a dedicated double-FAST refresh path, so retain a manual
  // refresh request until renderContents can issue its clean base pass.
  bool forcedRefreshPending = false;
  int cachedSpineIndex = 0;
  int cachedChapterTotalPageCount = 0;
  unsigned long lastPageTurnTime = 0UL;
  unsigned long pageTurnDuration = 0UL;
  // Signals that the next render should reposition within the newly loaded section
  // based on a cross-book percentage jump.
  bool pendingPercentJump = false;
  // Normalized 0.0-1.0 progress within the target spine item, computed from book percentage.
  float pendingSpineProgress = 0.0f;
  bool pendingScreenshot = false;
  bool pendingSyncSaveError = false;
  // Consecutive page-load failures. Each failure drops the section and rebuilds on the next render,
  // which recovers a transiently corrupt cache; capped so a persistently bad page can't spin forever.
  uint8_t pageLoadRetryCount = 0;
  static constexpr uint8_t MAX_PAGE_LOAD_RETRIES = 3;
  bool skipNextButtonCheck = false;  // Skip button processing for one frame after subactivity exit
  bool automaticPageTurnActive = false;
  bool showBookmarkMessage = false;
  // "No dictionary set" popup, shown when a lookup is triggered without a configured dictionary.
  bool showDictionaryMessage = false;
  unsigned long dictionaryMessageTime = 0UL;
  // [2026-10-16] 截图成功 toast: 显示截图落盘的目录地址(图书自身目录)。复用 bookmark message 同款机制
  //   (showBookmarkMessage / bookmarkMessageTime), 在 render 末尾叠绘、loop 超时清除。
  bool showScreenshotToast = false;
  std::string screenshotToastMsg;
  unsigned long screenshotToastTime = 0UL;
  // [2026-11-13 用户指令] 最后一页再按"下一页"不再跳 End-of-book 屏, 改弹 toast"已经是最后一页"
  //   (STR_ALREADY_LAST_PAGE)。复用 bookmark message 同款机制: loop 超时清除, render 末尾叠绘 GUI.drawPopup。
  bool showLastPageMessage = false;
  unsigned long lastPageMessageTime = 0UL;
  bool ignoreNextConfirmRelease = false;
  // [2026-11-23 迭代18 用户指令] 书签页"返回上一级"回菜单页: 打开书签列表前置位, 其 result
  //   为取消(Back/空列表路径)时由 progressChangeResultHandler 重开阅读菜单。打开书签(跳转)
  //   的正常路径立即清除。
  bool reopenMenuAfterBookmarksCancel_ = false;
  bool currentPageBookmarked = false;
  // Idle-time glyph prewarm: after a page settles, scan the LIKELY next page
  // (scan mode draws nothing) and load its missing glyphs from SD during idle,
  // so the next turn's in-render prewarm is a cache hit instead of ~100 ms of
  // SD reads on the page-turn critical path. One attempt per position.
  int idlePrewarmSpine = -1;
  int idlePrewarmPage = -1;
  unsigned long lastRenderCompleteMs = 0;
  // [2026-11-11 构建可取消] 前台阻塞构建(render 任务)与输入轮询(loop 任务)的跨任务标志。
  //   foregroundBuildActive_ —— render 任务在"构建到目标页"块(startBuild + chunk 循环)期间置位,
  //     任一出口复位; loop() 据此拦截 Back 键(正常 Back 走 handleBackNavigation 会抢 renderingMutex,
  //     阻塞到构建结束才生效, 起不到"中途逃出"作用)。
  //   buildCancelRequested_ —— loop() 检测到构建期 Back 后置位; render 构建循环在 chunk 边界消费:
  //     suspendBuild() 落盘 partial(已铺页不丢) + 还原到跳转前最后成功显示的位置。
  //   cancelRestoreSpine_/cancelRestorePage_ —— 每次"页面成功渲染显示"后记录(renderContents 之后),
  //     取消时还原; -1 = 本会话尚无成功渲染(取消兜底渲染目标章第 0 页, partial 覆盖即秒开)。
  std::atomic<bool> foregroundBuildActive_{false};
  std::atomic<bool> buildCancelRequested_{false};
  int cancelRestoreSpine_ = -1;
  int cancelRestorePage_ = -1;
  bool bookmarkRemoved = false;  // true when last toggle removed (controls popup text)
  std::vector<BookmarkEntry> cachedBookmarks;
  // Tracks whether this book is currently removed from Recent Books by the
  // removeReadBooksFromRecents feature (set at End-of-Book, cleared if paged back in).
  bool recentsEntryRemoved = false;
  unsigned long bookmarkMessageTime = 0UL;
  // Set when the reader is left at end-of-book and SETTINGS.moveFinishedToReadFolder is on.
  // Consumed in onExit() to relocate the finished book into /Read/.
  bool pendingReadFolderMove = false;
  // Next-book suggestion menu for the End-of-Book screen
  EndOfBookOptions endOfBookOptions;

  // Footnote support
  std::vector<FootnoteEntry> currentPageFootnotes;
  struct SavedPosition {
    int spineIndex;
    int pageNumber;
  };
  static constexpr int MAX_FOOTNOTE_DEPTH = 3;
  SavedPosition savedPositions[MAX_FOOTNOTE_DEPTH] = {};
  int footnoteDepth = 0;

  // Viewport of the last render(), captured so loop()'s lazy partial-extension start
  // builds with IDENTICAL layout parameters to the pages already rendered (a mismatch
  // would paginate differently than the partial being extended). 0 = no render yet.
  uint16_t buildViewportWidth = 0;
  uint16_t buildViewportHeight = 0;
  // Set when the lazy extension start failed, so loop() doesn't retry (and log) every
  // tick; the blocking extension in render() remains the fallback past the watermark.
  bool partialRebuildStartFailed = false;

  // Last position persisted by render()'s saveProgress, used to skip redundant
  // writeAtomic calls on no-op re-renders (menu/bookmark/screenshot).
  int lastSavedSpineIndex = -1;
  int lastSavedPage = -1;
  int lastSavedPageCount = -1;

  void renderContents(std::unique_ptr<Page> page, int orientedMarginTop, int orientedMarginRight,
                      int orientedMarginBottom, int orientedMarginLeft);
  void renderStatusBar() const;
  // Pages laid out per incremental-build pump: on the render path (catching up to the page
  // being shown) and per loop() tick (background build of a large chapter). Kept small so a
  // background build chunk never noticeably delays input or a pending render.
  static constexpr int BUILD_PAGES_PER_CHUNK = 8;
  static constexpr int BACKGROUND_BUILD_PAGES_PER_TICK = 2;

  // MEMFIX-PORT: background-build heap floor; portable
  // Skip background build ticks below this free-heap floor. The parse path grows
  // word vectors of heap strings — throwing allocations that abort() on OOM under
  // -fno-exceptions (field crash: bad_alloc in ParsedText::addWord during a
  // background tick under heap pressure). The tick is deferrable work:
  // page-turn transients free up between turns and the build resumes; the render
  // path still builds the page it actually needs regardless of this floor.
  static constexpr size_t BACKGROUND_BUILD_MIN_FREE_HEAP = 32 * 1024;
  // Fragmentation floor for the same gate: a tick passed the free-heap floor at
  // 34.7 KB free but the largest block was ~11 KB, and a parse allocation inside the
  // tick aborted anyway. Free heap says how much memory exists; maxAlloc says whether
  // any single allocation can actually have it. The value also keeps the advance-table
  // batch path (16 KB scratch) viable during builds.
  // [2026-11-25 v7.5 16→14KB] 与 Section.cpp 的 SECTION_BUILD_MIN_MAX_ALLOC 同步降档:
  //   实测 largest=16372B(差 12 字节)零页 abort 弹"索引失败", 而 13.9KB 构建实际能活。
  static constexpr size_t BACKGROUND_BUILD_MIN_MAX_ALLOC = 14 * 1024;
  // Gate for a background build tick: true when the heap can take parse allocations.
  // Updates buildHeapPaused as a side effect.
  bool buildTickHeapGate();
  // True while the background build is gated on the heap floors. Lets skipLoopDelay()
  // return the loop to normal delay/power-saving during the pause: isBuilding() stays
  // true the whole time, and without this the loop would spin at full CPU speed doing
  // no build work — indefinitely, if the build context itself keeps the heap low.
  bool buildHeapPaused = false;
  // Heap floor for optional render-adjacent work (idle prewarm). Page
  // deserialization (TextBlock word vectors/strings) and glyph caching allocate
  // through throwing paths that abort() on OOM; skip deferrable work below it.
  static constexpr size_t RENDER_MIN_FREE_HEAP = 24 * 1024;
  // [2026-11-07 用户指令: 恢复"打开即释放"(2026-10-31 F2 方案)] EPUB 阅读会话无条件
  //   baseless —— onEnter 即 display.setBaselessMode(true) 释放 52KB _prevFb + 白刷周期 7
  //   (8 白 1 黑), 阅读期恒 LUT_SOFT 白闪(~600ms)。原"图片/文本 EPUB 分类"方案(元数据
  //   阈值/占比/前十页采样四版迭代)整体废弃删除 —— 文本类差分快刷实测不可用(中文 glyph
  //   OOM tofu / 插图提取 OOM abort)。classificationDone_ 成员随采样块一并移除。
  //   退出 onExit 每次无条件 silentRestart(2026-11-07 用户指令: 取消 ensure 回收, 每次退出
  //   都静默重启): blackFlashBeforeRestart(GC) + ESP.restart, 开机首帧从控制器 RST+全初始化
  //   干净态 GC = 等同 reflash 清屏, 根治白刷 seat 退出残影。代价 ~2-3s 过场。
  // How many pages to keep laid out ahead of the reader for a still-building section. A page
  // turn is ~1s on e-ink and a page builds in ~30ms, so the reader can't out-click the builder
  // -- a tiny buffer is enough. The background build stops once the watermark is this far
  // ahead and resumes as the reader advances; building unbounded instead locked up input by
  // monopolizing the RenderLock. A giant single-spine book therefore never finalizes its .bin
  // in one sitting -- instant reopen comes from Section::suspendBuild() persisting the pages
  // already laid out as a partial file on exit/sleep.
  // [2026-11-07 用户指令 5→1] "缓存到下一页就行, 不要一直缓存整一章": 后台构建仅保持比
  //   阅读位置多 1 页, 构建上下文(解析器+整章 token)用完即弃(构建完成 build_.reset(),
  //   Section.cpp:677), 页面数据落盘 SD 按需读(loadPage)——与 TXT 的按字节偏移切页同思路。
  static constexpr int BUILD_WINDOW_AHEAD = 1;
  // Reopening a partial does NOT immediately restart its extension build (a whole-chapter
  // re-layout from page 0 -- minutes of background CPU + SD writes on a giant spine, wasted
  // when the reader never crosses the watermark that session). Instead loop() starts it once
  // the reader is within this many pages of the watermark: at ~30s per page read and ~100-300ms
  // per page rebuilt, this margin gives the rebuild ample runway to catch up (and finalize)
  // before the reader arrives.
  static constexpr int PARTIAL_REBUILD_START_MARGIN = 15;
  // Show the indexing popup when an initial build must lay out more than this many pages up front
  // (a deep resume/jump into a not-yet-built section), so it isn't a silent wait. Kept independent
  // of the small look-ahead window so ordinary landings stay popup-free.
  static constexpr int BUILD_POPUP_PAGE_THRESHOLD = 20;
  // Also show the popup when first building a spine larger than this (uncompressed bytes): its
  // whole HTML must be inflated before page 1 can lay out (the giant single-spine case), which is
  // a multi-second wait. Normal chapters are well under this and stay popup-free.
  static constexpr size_t BUILD_POPUP_BYTE_THRESHOLD = 96 * 1024;
  // Deadline backstop for the predictive gates above: if the blocking build-to-target still
  // hasn't produced the landing page this long after the build started, surface the popup
  // mid-build. Builds that finish under the deadline stay popup-free.
  static constexpr unsigned long BUILD_POPUP_DEADLINE_MS = 1000;
  // True only during onEnter's blocking build-to-target phase, until the popup has been
  // drawn. Gates showBuildPopup() so the parser's popup callback (which persists into
  // background buildSomeMore chunks) can never draw over a displayed page.
  bool buildPopupPending = false;
  // [2026-10-27 切页慢修复] 前台构建期 PrevFbReleaseScope 析构时 ensurePrevFrameBuffer()
  //   失败(构建把堆打碎, largest<52KB, 52KB 差分基准回不来)→ 置位本标志。此后每次渲染
  //   displayBuffer() 入口的自动 ensure 若也失败, 页面就走 baseless 全刷(白闪 ~600ms)——
  //   这就是"切页慢"的来源。tryRestorePrevFb() 在 loop() 构建结束/失败释放堆后重试恢复:
  //   先释放字形/advance 缓存换连续块(按需重载), 再 ensure。恢复成功即回到差分快刷。
  bool prevFbRestorePending_ = false;
  // [2026-10-27 选章修复] 选章跳转(SELECT_CHAPTER)置位, 标记"本次渲染需为选章释放 _prevFb 并在
  //   构建完成后静默重启回本书该页"。仅 SELECT_CHAPTER 设置(脚注 navigateToHref / 百分比跳转不置位),
  //   普通阅读翻页保持原差分快刷不动。render() 消费后置 false; 重启后 Activity 对象重建, 成员归零,
  //   不会死循环。
  bool chapterJumpPending_ = false;
  // [2026-11-25 v5.1 用户指令"返回不能卡住"] 文字设置面板 Back 落地时 handler 已先推屏"正在索引"
  //   持久 toast 并 section.reset(); 本标志让随后的重建(else 增量分支)无条件续接 INDEXING 弹窗
  //   —— 否则"HTML 已缓存 + 浅落点页"场景 showPopup 门梘认定为秒建而零提示, 数秒同步构建期间
  //   画面静止, 被感知为死机。重建分支消费后置 false。
  bool settingsRelayoutRebuild_ = false;
  // [2026-11-25 v7.5 预算耗尽不躺平] OOM 且重启预算已耗尽时, showBuildError 先做一次
  //   "原地深度释放+重试"(releaseSdCardFontCaches 促堆合并 → requestUpdate 重载重建),
  //   仍失败才弹"索引失败"。本标志保证每个预算周期最多重试一次(防原地死循环);
  //   在构建铺出 ≥1 页(恢复成功)的清零点复位, 给下一次失败留新的重试机会。
  bool buildInPlaceRetryUsed_ = false;
  // Draw the indexing popup mid-build (parser image-probe callback and deadline backstop).
  void showBuildPopup();
  // Remap the cached relative reading position once the section's real page count is known
  // (used after a settings change re-paginates a chapter). Returns true if currentPage moved.
  // No-op while the section is still building or when the pagination is unchanged (plain resume).
  bool applyDeferredReposition();
  // [2026-10-27 切页慢修复] prevFbRestorePending_ 置位后由 loop() 在构建结束/失败点调用:
  //   释放字形/advance 缓存(堆最大连续块回弹)→ ensurePrevFrameBuffer() 重试恢复 52KB
  //   差分基准。成功 → 回到差分快刷; 失败 → 保持 baseless 降级(只慢, 不错)。
  void tryRestorePrevFb();
  bool saveProgress(int spineIndex, int currentPage, int pageCount);
  // Jump to a percentage of the book (0-100), mapping it to spine and page.
  // [2026-11-11] 菜单"跳转"入口已改为章内页码跳转(GO_TO_PAGE), 本函数不再被任何入口调用;
  //   整书百分比机制本体保留(与 DICTIONARY 同款"入口摘除、本体保留"惯例), 恢复整书跳转时复用。
  void jumpToPercent(int percent);
  // 【作用】处理阅读菜单回传的动作。[2026-11-11] GO_TO_PAGE 分支需菜单回传的章内页码。
  // 【入参】action   —— 菜单动作枚举;
  //         jumpPage —— GO_TO_PAGE 时为 PageJumpPopup 输入的 1-based【当前章节内】显示页
  //                      (1..estimatedTotalPages); 其它动作传 -1(默认)无意义。
  // 【返回值】无。
  void onReaderMenuConfirm(EpubReaderMenuActivity::MenuAction action, int jumpPage = -1);
  // Opens the reader menu for the current position (short-press Confirm)
  void openReaderMenu();
  void openDictionaryWordSelect();
  // Returns true if sync acted (launched, or surfaced a save error); false if it was a no-op
  // because no KOReader credentials are stored.
  bool launchKOReaderSync();
  void applyOrientation(uint8_t orientation);
  void toggleAutoPageTurn(uint8_t selectedPageTurnOption);
  void pageTurn(bool isForwardTurn);
  void loadCachedBookmarks();
  void addBookmark();
  void updateBookmarkFlag();

  // [2026-10-19] 阅读时长累计(与 TxtReaderActivity 同范式): 本书累计秒数落盘在
  //   <cachePath>/reading_time.bin(4 字节小端), 会话内以 sessionStartMs_ 增量合并。
  uint32_t readingSecondsTotal_ = 0;  // 本书已累计阅读秒数(退出时落盘)
  uint32_t sessionStartMs_ = 0;       // 本次会话起始 millis()
  uint32_t loadReadingSeconds() const;
  void saveReadingSeconds(uint32_t totalSeconds);

  // Footnote navigation
  void navigateToHref(const std::string& href, bool savePosition = false);
  void restoreSavedPosition();

 public:
  explicit EpubReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::unique_ptr<Epub> epub,
                              int initialRefreshCountdown)
      : Activity("EpubReader", renderer, mappedInput),
        epub(std::move(epub)),
        pagesUntilFullRefresh(initialRefreshCountdown) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&& lock) override;
  // Full CPU speed + fast loop ticks while a section build runs: at the low-power
  // frequency a giant chapter's background rebuild stretches from ~40s to many
  // minutes, so the reader exits before it can finalize and the next open restarts
  // it from page 0. Reverts to normal power behavior the moment the build finishes,
  // and while the build is heap-paused (no work is happening, so spinning at full
  // speed would only burn battery; the paused gate still retries every loop pass).
  bool skipLoopDelay() override { return section && section->isBuilding() && !buildHeapPaused; }
  bool isReaderActivity() const override { return true; }
  // 【作用】自动翻页期间阻止系统定时关机/自动休眠。
  //   EPUB 自动翻页(automaticPageTurnActive)是纯定时器翻页, 不产生按键/触摸/倾角/晃动等用户
  //   活动信号, main.cpp:2294 的续期条件抓不到 → 读到一半会被 enterDeepSleep 打断。返回 true
  //   后 main.cpp:2296 每帧把 lastActivityTime 钉在当下(=休眠计时关闭); 关掉自动翻页或退出本页
  //   后返回 false, 计时从最后一次续期时刻重新计满(默认 5 分钟 / POWCHECK 1 分钟)。
  // 【入参】无。
  // 【返回值】bool —— true=自动翻页激活(automaticPageTurnActive), 禁止自动休眠;
  //                   false=未开自动翻页, 保持默认休眠策略。
  bool preventAutoSleep() override { return automaticPageTurnActive; }
  bool handleForcedRefresh() override {
    {
      RenderLock lock(*this);
      pagesUntilFullRefresh = 1;
      forcedRefreshPending = true;
    }
    requestUpdate();
    return true;
  }
  ScreenshotInfo getScreenshotInfo() const override;
  CrossPointPosition getCurrentPosition() const;
};
