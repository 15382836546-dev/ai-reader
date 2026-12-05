#include "EpubReaderActivity.h"

#include <Epub/Page.h>
#include "network/ReadProgressReporter.h"  // 阅读退出时关闭计时器并上报时长
#include <Epub/blocks/TextBlock.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>         // 全局 display: 惰性提取前临时 release _prevFb 腾 ~43KB 连续块给 inflate 滑窗
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <esp_system.h>

#include <algorithm>
#include <cstring>  // strcmp: usedBookFont 判据(本书字体 vs 全局字体)
#include <functional>
#include <iterator>
#include <limits>

#include "../../util/BookmarkFile.h"
#include "BookmarkEntry.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "DictionaryWordSelectActivity.h"
#include "EpubReaderBookmarksActivity.h"
#include "EpubReaderChapterSelectionActivity.h"
#include "EpubReaderFootnotesActivity.h"
// [2026-11-11] "EpubReaderPercentSelectionActivity.h" include 已移除: 菜单跳转入口改为
//   章内页码跳转(GO_TO_PAGE), 整书百分比滑条不再被引用(活动文件本体保留, 见 jumpToPercent 注释)。
#include "EpubReaderUtils.h"
// [2026-11-26 本书样式] onEnter 读 sidecar 置整套 RAM 覆盖 / onExit 清覆盖。
//   (MyFontsActivity include 已随 BOOK_FONT 菜单项并入文字设置面板字体 tab 一并移除;
//    Book 模式 MyFontsActivity 本体保留但当前无入口。)
#include "../../util/BookStylePref.h"
#include "KOReaderCredentialStore.h"
#include "KOReaderSyncActivity.h"
#include "MappedInputManager.h"
#include "ProgressMapper.h"
// [2026-09-08] QrDisplayActivity.h 移除: DISPLAY_QR 菜单项下线后无引用。
#include "ReaderUtils.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"  // [2026-11-11 空闲全卸载] onExit 调 sdFontSystem.unloadForIdle(renderer)
#include "TextSettingsPanelActivity.h"  // [2026-11-25] 阅读菜单"文字设置"面板(大小/版式)
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookmarkUtil.h"
#include "util/ScreenshotUtil.h"
#include "NvsStore.h"        // NvsStore::instance().setReopenFile(7, path): 静默重启前写 type=7, 供重启后回文件浏览器
#include "SilentRestart.h"   // silentRestart(): 软重启整理堆碎片并跳过启动屏, 按 reopenType 恢复上一界面

namespace {
// 自动翻页间隔现在以"秒"为单位(SETTINGS.readerAutoTurnOption), 由菜单的 PageJumpPopup 直接给出秒数,
// 不再需要"档位索引 → 每分钟页数"的映射表。
constexpr size_t initialBookmarkCacheCapacity = 16;
constexpr float bookmarkProgressEpsilon = 0.0001f;

int clampPercent(int percent) {
  if (percent < 0) {
    return 0;
  }
  if (percent > 100) {
    return 100;
  }
  return percent;
}

// SD card folder finished books are moved into. Single source of truth for the path.
// constexpr ⇒ lives in flash .rodata, no DRAM cost.
constexpr char READ_FOLDER[] = "/read";

// True if path is inside READ_FOLDER (starts with "<READ_FOLDER>/"). Non-allocating so
// it is cheap to call from loop(), and avoids reintroducing a separate "/Read/" literal.
bool isInReadFolder(const std::string& path) {
  constexpr size_t n = sizeof(READ_FOLDER) - 1;  // length of "/Read" (excludes NUL)
  return path.size() > n && path.compare(0, n, READ_FOLDER) == 0 && path[n] == '/';
}

// [2026-11-07 全局深色模式] 原 applyReaderDarkMode()(推屏前内容层整帧取反实现 EPUB 黑底白字)
//   已删除: 深色统走【facade 层全局反色】display.setInverted(facade 推屏时整帧取反, 绘制代码
//   零改动)。[2026-11-07 用户指令] 开机恒定深色已撤销, 默认白底黑字; setInverted 仅由 TXT 菜单
//   "深色"项运行时切换。[2026-11-23 用户指令"深色只影响阅读页"] 反色状态限定在阅读会话内:
//   onEnter 强制白底、onExit 强制恢复(见两处), 主页/文件浏览器等其它界面永不被反色。
//   内容层再取反会与全局反色
//   叠加成双重反色(变回白底)。黑基准差分模式(setBlackBaseMode)保留 —— 它是深色下的【刷新
//   策略】(黑基准 DU 差分无白闪), 与全局反色正交: 推屏时 facade 先把逻辑帧(白底黑字)取反成
//   物理黑底帧, 再与控制器黑基准做差分, "黑→黑"像素不驱动, 交互完全兼容(黑基分支内已有
//   _inverted 的 invertBytes 处理)。

// [2026-10-27 用户指令·重新授权] 构建期释放 _prevFb(52KB 差分基准)给分章构建让路。
// 【背景】2026-10-23 版"构建前释放 52KB _prevFb"曾被用户撤回; 2026-10-27 霍乱时期的爱情
//   切章实测(ELF f2914f782): 构建期 free 仅 ~59KB / largest ~31KB → SDCF 字形按需装载
//   全线失败(130+ 字形 overflow seek/read 连跪) → 失败风暴 + v13 整堆 dump 顶爆中断看门狗
//   (Interrupt wdt timeout on CPU1)整机重启。用户拍板: 构建期间重新释放 _prevFb。
// 【分工】主帧缓冲 48KB 已由 FrameBufferLoan 借出(2026-10-23 二次修复), 本 scope 补上
//   另外 52KB —— 前台构建期合计多出 ~100KB 连续堆, 字形 SD 装载不再被压垮。
// 【作用/入参/返回值】RAII: 构造 = display.releasePrevFrameBuffer()(幂等, null 直接返回);
//   析构 = display.ensurePrevFrameBuffer() 重建差分基准。
// 【入参 restorePendingFlag】(可空) 指向 Activity 的 prevFbRestorePending_。析构时
//   ensure 失败(构建把堆打碎, largest<52KB)→ 置位该标志, 交 loop() 的 tryRestorePrevFb()
//   在构建内存释放后重试恢复(先释放字形缓存换连续块)。不置位 = 永久丢失 52KB 基准,
//   之后每一页都走 baseless 全刷(白闪 ~600ms)—— 切页慢的直接来源(2026-10-27 log :9303)。
// 【安全性】释放期间任何 displayBuffer() 入口都会自动 ensurePrevFrameBuffer() 重建
//   (FreeInkDisplay 兜底, 绝不悬空); 重建失败(构建把堆打碎, largest<52KB)时该层自动
//   降级 baseless 全刷, 只损失差分不闪、不崩溃。重建回来的基准是全白, 下一帧整页重画
//   本来就全量出图, 无残影风险(构建失败路径还会走 showBuildError 弹窗/静默重启)。
struct PrevFbReleaseScope {
  bool* restorePendingFlag;
  explicit PrevFbReleaseScope(bool* restorePendingFlag_ = nullptr) : restorePendingFlag(restorePendingFlag_) {
    // [2026-10-31 打开即释放 _prevFb] baseless 模式下 _prevFb 本就为 null(整会话释放), 释放/重建
    //   皆为 no-op 且 ensure 恒返回 false; 若仍执行析构 ensure 会把 prevFbRestorePending_ 误置位
    //   (实为 baseless 设计态, 非失败), 故 baseless 下整段跳过——释放与恢复都交给 setBaselessMode。
    if (!display.isBaselessMode()) display.releasePrevFrameBuffer();
  }
  ~PrevFbReleaseScope() {
    if (display.isBaselessMode()) return;  // baseless: 无 _prevFb 可恢复, 跳过(避免误置 restorePending)
    if (!display.ensurePrevFrameBuffer()) {
      LOG_ERR("ERS", "ensurePrevFrameBuffer failed after build; baseless full-refresh fallback");
      if (restorePendingFlag) *restorePendingFlag = true;  // 交 loop() 的 tryRestorePrevFb() 重试
    }
  }
};

struct ProgressRange {
  float start;
  float end;
};

ProgressRange getPageProgressRange(const std::shared_ptr<Epub>& epub, const int spineIndex, const int page,
                                   const int pageCount) {
  if (pageCount <= 1) {
    return {epub->calculateProgress(spineIndex, 0.0f), epub->calculateProgress(spineIndex, 1.0f)};
  }

  const float step = 1.0f / static_cast<float>(pageCount - 1);
  const float anchor = std::clamp(static_cast<float>(page) * step, 0.0f, 1.0f);
  const float start = std::max(0.0f, anchor - (step * 0.5f));
  const float end = std::min(1.0f, anchor + (step * 0.5f));
  return {epub->calculateProgress(spineIndex, start), epub->calculateProgress(spineIndex, end)};
}

bool bookmarkMatchesProgress(const BookmarkEntry& bookmark, const int spineIndex, const int page, const int pageCount,
                             const ProgressRange& pageRange) {
  if (bookmark.computedSpineIndex == spineIndex && bookmark.computedChapterPageCount == pageCount &&
      bookmark.computedChapterProgress == page) {
    return true;
  }

  const float bookmarkProgress = std::clamp(bookmark.percentage, 0.0f, 1.0f);
  return bookmarkProgress + bookmarkProgressEpsilon >= pageRange.start &&
         bookmarkProgress - bookmarkProgressEpsilon <= pageRange.end;
}

// Pick a non-colliding destination path inside /Read/ for a finished book.
// Mirrors the suffixing scheme used elsewhere: "name.epub" -> "name (2).epub", etc.
std::string buildReadFolderDestination(const std::string& srcPath) {
  const size_t lastSlash = srcPath.rfind('/');
  const std::string filename = (lastSlash != std::string::npos) ? srcPath.substr(lastSlash + 1) : srcPath;

  Storage.mkdir(READ_FOLDER);
  std::string dstPath = std::string(READ_FOLDER) + "/" + filename;
  if (!Storage.exists(dstPath.c_str())) {
    return dstPath;
  }

  const size_t dotPos = filename.rfind('.');
  const std::string base = (dotPos != std::string::npos) ? filename.substr(0, dotPos) : filename;
  const std::string ext = (dotPos != std::string::npos) ? filename.substr(dotPos) : "";
  int suffix = 2;
  do {
    dstPath = std::string(READ_FOLDER) + "/" + base + " (" + std::to_string(suffix) + ")" + ext;
    suffix++;
  } while (Storage.exists(dstPath.c_str()) && suffix < 100);
  return dstPath;
}

// Relocate a finished book and its cache dir into /read/, keep it in recents by
// repointing its entry to the new path, and repoint the resume pointer too.
// On rename failure: LOG_ERR and leave everything in place (no UI alert subsystem here).
void moveFinishedBookToReadFolder(const std::string& srcPath, const std::string& dstPath,
                                  const std::string& oldCachePath) {
  LOG_INF("ERS", "Moving finished epub: %s -> %s", srcPath.c_str(), dstPath.c_str());
  if (!Storage.rename(srcPath.c_str(), dstPath.c_str())) {
    LOG_ERR("ERS", "Failed to move finished book to '/Read' folder");
    return;
  }

  // Cache dir is keyed by hash of the epub path (see Epub ctor), so it must be re-keyed.
  const std::string newCachePath = "/.aireader/epub_" + std::to_string(std::hash<std::string>{}(dstPath));
  if (!oldCachePath.empty() && Storage.exists(oldCachePath.c_str())) {
    if (!Storage.rename(oldCachePath.c_str(), newCachePath.c_str())) {
      LOG_ERR("ERS", "Failed to rename cache dir %s -> %s (non-fatal)", oldCachePath.c_str(), newCachePath.c_str());
    }
  }

  // Keep the book in recents (crossink behavior): repoint the entry to its new
  // location instead of dropping it. updatePath persists on success.
  RECENT_BOOKS.updatePath(srcPath, dstPath, oldCachePath, newCachePath);
  if (APP_STATE.openEpubPath == srcPath) {
    APP_STATE.openEpubPath = dstPath;
    APP_STATE.saveToFile();
  }
}

}  // namespace

void EpubReaderActivity::onEnter() {
  Activity::onEnter();

  // [2026-11-23 用户指令"深色只影响阅读页"+"做成记忆开关"] 深色(反色)状态限定在阅读会话内:
  //   进入阅读器按持久化开关 SETTINGS.readerDarkMode 应用(TXT 菜单"深色"/EPUB 菜单"深色"
  //   切换并落盘), 退出阅读器 onExit 强制恢复白底 —— 主页/文件浏览器/设置等其它界面永不被反色。
  display.setInverted(SETTINGS.readerDarkMode != 0);

  if (!epub) {
    return;
  }

  // [2026-11-26 本书样式] 进书读本书 bookstyle.bin sidecar → 置整套 RAM 覆盖(SETTINGS.bookStyle):
  //   字体/字号/布局(行距/对齐/页边距)/样式(字间距/段落缩进/段间距/专注阅读/断字)。
  //   生效值统一走 SETTINGS.eff*(readerRenderSpec/边距/字体解析单一口径); spec 进 SCT 缓存
  //   校验, 本书参数与全局不同即自动重建。
  //   本书字体加载失败的降级链在 ensureLoaded 内(本书→全局→flash 内置, 绝不清全局设置)。
  {
    BookStylePref::Data data;
    if (BookStylePref::read(epub->getCachePath(), data)) {
      BookStylePref::applyToOverride(SETTINGS.bookStyle, data);
      SETTINGS.bookStyle.active = true;
      LOG_INF("ERS", "Book style override: font='%s' pt=%u ls=%u margin=%u", data.family, data.fontPointSize,
              data.lineSpacingPct, data.screenMargin);
    } else {
      // [2026-11-26 用户指令"书没有记录时要有默认配置"] 无 sidecar(绝大多数书)→ 套用一套
      //   【固定的默认配置】, 而不是照抄全局(照抄全局 = 改全局会串到没配过的书):
      //   字体=简体中文 NotoSansSC(SD 上的 /fonts/NotoSansSC/, 家族名按注册表解析, 解析不到
      //   则退到注册表里评分最高的中文字体家族, 再没有才留空=跟随全局字体),
      //   字号 14pt, 行距 1.0, 字间距 0, 额外段落间距=标准, 段落缩进 0, 对齐=截断,
      //   屏幕边距 0, 样式两项(专注阅读/断字)全关。
      //   只落 RAM 不写 SD —— 用户真改了某项才由面板写 bookstyle.bin(否则每次进书都写卡)。
      BookStylePref::applyToOverride(SETTINGS.bookStyle, BookStylePref::dataFromDefaults(&sdFontSystem.registry()));
      SETTINGS.bookStyle.active = true;
      LOG_INF("ERS", "Book style default: font='%s' pt=%u ls=%u margin=%u", SETTINGS.bookStyle.family,
              SETTINGS.bookStyle.fontPointSize, SETTINGS.bookStyle.lineSpacingPct,
              SETTINGS.bookStyle.screenMargin);
    }
    // [2026-11-26 修复"选了本书字体下次进来没打回去"] 与 TXT 同款(TxtReaderActivity::onEnter
    //   :202): EPUB onEnter 此前【从不】按生效值显式换装 —— 本书 sidecar 记的家族 ≠ 当前驻留
    //   家族(开机装的全局家族)时, getReaderFontId 经 resolveFontId 查不到该家族返回 0,
    //   spec.font 落回内置/全局字体 → 本书字体失效。必须在覆盖置位后显式 ensureLoaded 一次:
    //   按本书家族+字号换装(≈150ms SD 读), 失败降级链在 ensureLoaded 内(本书→全局→内置)。
    //   【持锁】ensureLoaded 会 delete/create 字体对象(换装 = 先卸载旧实例再载新), 必须与
    //   渲染任务串行。注意 ActivityManager 调 onEnter 前【已释放】RenderLock
    //   (ActivityManager.cpp:214 注释 "onEnter may acquire its own lock"), 所以这里自己取锁。
    {
      RenderLock lock;
      sdFontSystem.ensureLoaded(renderer);
    }
  }

  // [2026-11-07 用户指令: 恢复"打开即释放"(回 2026-10-31 F2 方案)] 文本类差分快刷实测
  //   "完全不行"(中文 glyph 缓存 OOM → tofu / 插图提取 OOM → abort), 分类方案(元数据阈值
  //   / 占比 / 前十页采样)全部废弃。整本 EPUB 阅读会话无条件: onEnter 即释放 52KB _prevFb
  //   进 baseless 全刷模式, 阅读期每帧走白刷(LUT_SOFT)。
  // 作用: display.setBaselessMode(true) —— 释放 52KB _prevFb + 置 _baselessMode; 整个阅读
  //       会话无差分快刷(每帧全刷), 换取阅读期 52KB 连续堆给字形/构建/图解码。
  //       重复调用幂等(释放/ensure 均幂等), 静默重启重进本 Activity 安全。
  display.setBaselessMode(true);
  // 作用: display.setWhiteFlashPeriod(0) —— [2026-11-07 用户指令] 翻页保持黑闪: period=0 时
  //       baseless 分支 ++count > 0 恒真 → 每帧走 LUT_GC 黑闪全清(~880ms), 不再出现白刷。
  //       必须在 setBaselessMode(true) 之后调用(setBaselessMode 会把周期重置为默认 0,
  //       这里显式写 0 是自文档化, 也防日后默认值变动)。
  //       [2026-11-07 黑基准差分] 本设置仅对 baseless 降级分支生效; 下方进入黑基模式后
  //       displayBuffer 走黑基分支(不用白刷周期), 本调用保留为退出黑基后的兜底语义。
  display.setWhiteFlashPeriod(0);
  // 作用: display.setBlackBaseMode(true) —— [2026-11-07 用户指令"纯黑作为默认页以黑为差分, 不保存
  //       差分帧"] 进入黑基准差分模式: 控制器 old RAM(0x10) 建立帧写一次全黑, 此后恒黑不再写;
  //       每帧只写新帧(0x13), LUT_DU 对比"黑 old vs 黑底新帧"逐像素差分 → 翻页只有文字翻转,
  //       黑底不驱动 → 【无整屏白闪】; 差分基准是常量黑, 不需要 52KB 帧缓存(_prevFb 保持释放)。
  //       建立帧(本会话第一次推屏) = 0x10 写黑 + GC 强驱(~880ms 黑闪一次); 周期清残影预约
  //       (forceFullClearNext)在本模式下消费为"跳过 0x10 的 GC"。仅 e39p1 家族生效。
  //       退出时 onExit 须先 setBlackBaseMode(false) 再 setBaselessMode(false)(顺序见 onExit)。
  display.setBlackBaseMode(true);

  // [2026-10-27 EPUB 开书失败重启配套] 阅读器已成功进入 = 本次重开成功 → 清零
  //   main.cpp 的"开书失败静默重启"预算(txtBuildRestart*, TXT/EPUB 共用):
  //   预算只统计【连续】失败 —— 与 TXT 命中完整缓存即 txtBuildRestartBudgetReset()
  //   同语义; 不清零的话, 同一次开机链里多本不同书各失败一次会累计误伤(超 3 次后
  //   之后的开书失败不再自动重启)。
  // 作用: txtBuildRestartBudgetReset() —— RTC_NOINIT 计数非 0 时归零(已可信魔数才动)。
  txtBuildRestartBudgetReset();

  ImageBlock::clearSessionRenderFailures();
  // Lazy image extraction: section builds only header-probe images, so the first
  // render of an image page pulls the file out of the EPUB through this hook.
  // [2026-09-23 根因] 惰性提取在页面绘制中途执行(ImageBlock::render), 主帧缓冲正被绘制、无法借给
  //   buildscratch, streaming 解压的 InflateStream::init(true) 需 ~43KB 连续块(32KB 滑窗+~11KB 状态),
  //   阅读器常态堆 largest 仅 ~17KB → "[ZIP] Failed to init inflate stream" → 图片永远提取失败、区域空白。
  // [2026-09-22 修复 · 代码层适配任意 epub] 不再依赖"释放 52KB _prevFb 腾空洞 + realloc"的脆弱路径
  //   (realloc 失败时图片仍空白, 且 free+realloc 会让最大连续块随会话衰减, 见 GfxRenderer.cpp:180),
  //   改为把 _prevFb 直接"借出"给 buildscratch(保持分配、不 free): 提取前 lendPrevFrameBufferStorage(),
  //   提取后 returnPrevFrameBufferStorage()。EPUB 惰性提取时 buildscratch 单槽为空(主帧缓冲未借出),
  //   init(true) 的 claim(43KB) 命中 52KB _prevFb → state+window 零堆占用, 对任意 DEFLATED 压缩图的
  //   epub 都稳定出图。_prevFb 解压期被 tinfl 写脏, 故返回前置 forceSoftClearNext(), 下一次 displayBuffer
  //   会把 _prevFb 清白 + 强制 FULL_REFRESH + 重存为新帧基准(见 FreeInkDisplay::displayBuffer 的
  //   _forceFullClear 分支), 不会残影。代价: 含图页首次访问多一次 GC 全清闪(与改前一致, 提取结果落盘后不再触发)。
  ImageBlock::setExtractor(epub.get(), [](void* ctx, const char* src, const char* dest) {
    // 作用: display.lendPrevFrameBufferStorage() —— 把 _prevFb(52KB)借出给 buildscratch(保持分配不 free);
    //       提取中途主帧缓冲未借出(buildscratch 单槽空), 本借出稳占该槽; extractItemToFile →
    //       ZipFile::readFileToStream → InflateStream::init(true) 的 claim(43KB) 命中 52KB _prevFb →
    //       state+window 零堆, 对任意 DEFLATED 压缩图 epub 稳定出图。baseless 下 _prevFb 为 null、
    //       lend 返回 false, 自动回退旧堆路径(与改前一致)。
    display.lendPrevFrameBufferStorage();
    const bool ok = static_cast<Epub*>(ctx)->extractItemToFile(src, dest);
    // 作用: display.returnPrevFrameBufferStorage() —— 仅从 buildscratch 注销 _prevFb(不 free);
    //       _prevFb 仍持 tinfl 状态/滑窗垃圾。
    display.returnPrevFrameBufferStorage();
    // 作用: display.forceFullClearNext() —— 下一次 displayBuffer 清白 _prevFb + 强制 FULL_REFRESH +
    //       重存新帧基准, 消除脏基准残影; [2026-11-06 白刷→黑刷] 原 forceSoftClearNext(白闪)改
    //       forceFullClearNext(GC 黑闪 ~880ms), 用户指令"所有触发白刷的操作都改成黑刷"。全清语义不变。
    //       [2026-11-16 黑基豁免] 黑基模式下差分基准是控制器 0x10 恒黑常量, tinfl 写脏的是
    //       scratch 池(非基准) —— 无基准可脏, 无需 GC 重对齐; 且黑基分支把本预约消费成一次
    //       GC 黑闪(~880ms), 每个首次图片页白付一次黑闪(实机 log: 提取失败页连 GC)。故黑基
    //       会话跳过; 非 e39p1(非黑基)保持原语义。
    if (!display.isBlackBaseMode()) display.forceFullClearNext();
    return ok;
  });

  // [2026-10-10] 解码前释放 _prevFb 给 ~20KB JPEG 解码器腾连续 DRAM——直接照 PdfReaderActivity
  // 解码前后"释放/恢复"逻辑, 确定性解决 no-PSRAM 板 largest<20KB 的 OOM(不再依赖堆"好转"才重试)。
  // before: 释放 52KB _prevFb; 屏上解码(isPrefetch=false)再 forceSoftClearNext() 让下次 displayBuffer
  //   走白闪全清+重种基准([2026-10-23] 原 GC 黑闪改 LUT_SOFT 白闪), 杜绝差分残影(与 PdfReaderActivity::render 解码前同款)。
  // after: 解码后重建 _prevFb 差分基准(displayBuffer 入口也会自动 ensure, 此处提前恢复状态一致)。
  // 此 hook 仅 EpubReaderActivity 注册; TxtReader 如需同效可同样 set(共享 static, 同会话不并发)。
  ImageBlock::setDecodeMemoryHook(this,
    [](void* /*ctx*/, bool isPrefetch) {
      display.releasePrevFrameBuffer();                 // 释放 52KB 连续 DRAM 给解码器(黑基下=释放 scratch 池)
      // [2026-11-16 黑基豁免] 黑基下解码释放/重建的是 scratch 池(非差分基准), 无基准可脏;
      //   且 forceFullClearNext 在黑基分支会被消费成 GC 黑闪(~880ms) —— 屏上解码页白付一次。
      //   故黑基会话跳过; 非 e39p1(非黑基)保持原语义([2026-11-06 白刷→黑刷])。
      if (!isPrefetch && !display.isBlackBaseMode()) display.forceFullClearNext();
    },
    [](void* /*ctx*/, bool /*isPrefetch*/) {
      display.ensurePrevFrameBuffer();                  // 解码后恢复差分基线
    });

  // Configure screen orientation based on settings
  // NOTE: This affects layout math and must be applied before any render calls.
  ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);

  epub->setupCacheDir();

  // [2026-10-19] 阅读时长累计(与 TxtReaderActivity 同范式): cache 目录就绪后读回本书累计秒数,
  //   并记录会话起点; onExit 时 合并落盘 + openReaderMenu 时 累计+增量 传给菜单三列统计第一列。
  readingSecondsTotal_ = loadReadingSeconds();
  sessionStartMs_ = millis();

  // [2026-11-21 自动翻页开机恢复] 静默重开/重新进书时按 NVS 持久值恢复自动翻页
  //   (SETTINGS.readerAutoTurnOption, 单位秒, 0=关; toggleAutoPageTurn 内部做 0/>60 关闭、
  //   复位 lastPageTurnTime 计时起点)。此前仅阅读菜单返回路径(EpubReaderActivity.cpp
  //   startActivityForResult 回调)调 toggleAutoPageTurn —— 首次进书永远"关", 必须
  //   开一次菜单再返回才激活(用户实测: 静默重开书后 2s 自动翻页不执行, 进 Menu 返回才好)。
  //   与 TxtReaderActivity::onEnter 的 autoTurnOption_ = SETTINGS.readerAutoTurnOption 同范式。
  //   时序安全: 此处 section 尚未创建(首建在 render 的 :1608), toggle 的 section.reset()
  //   分支为 no-op; 恢复后首个 2s 间隔从本时刻起算, 与菜单里开启的计时语义一致。
  toggleAutoPageTurn(SETTINGS.readerAutoTurnOption);

  bool hasResumeRecord = false;
  HalFile f;
  if (Storage.openFileForRead("ERS", epub->getCachePath() + "/progress.bin", f)) {
    uint8_t data[6];
    int dataSize = f.read(data, 6);
    if (dataSize == 4 || dataSize == 6) {
      currentSpineIndex = data[0] + (data[1] << 8);
      nextPageNumber = data[2] + (data[3] << 8);
      if (nextPageNumber == UINT16_MAX) {
        // UINT16_MAX is an in-memory navigation sentinel for "open previous
        // chapter on its last page". It should never be treated as persisted
        // resume state after sleep or reopen.
        LOG_DBG("ERS", "Ignoring stale last-page sentinel from progress cache");
        nextPageNumber = 0;
      }
      cachedSpineIndex = currentSpineIndex;
      hasResumeRecord = true;
      LOG_DBG("ERS", "Loaded resume record: %d, %d", currentSpineIndex, nextPageNumber);
    }
    if (dataSize == 6) {
      cachedChapterTotalPageCount = data[4] + (data[5] << 8);
    }
  }
  // [2026-09-16] No reading record -> open the first page of actual content.
  // Prefer an explicit guide "start" (getSpineIndexForTextReference). Many EPUBs
  // (e.g. calibre output) have no guide "start" AND put a titlepage.xhtml cover at
  // spine 0 that renders blank on e-ink, so when there is no guide we also skip a
  // leading cover/title page and land on readable text. Guarded by hasResumeRecord
  // so a genuine resume at chapter 0 is never overridden (old code fired on
  // currentSpineIndex==0 and wrongly reset a real chapter-0 resume).
  if (!hasResumeRecord) {
    int openIndex = epub->getSpineIndexForTextReference();  // 0 when no guide "start"
    if (openIndex == 0 && epub->getSpineItemsCount() > 1) {
      const std::string& firstHref = epub->getSpineItem(0).href;
      if (firstHref.find("titlepage") != std::string::npos ||
          firstHref.find("cover") != std::string::npos ||
          firstHref.find("front") != std::string::npos) {
        openIndex = 1;
      }
    }
    currentSpineIndex = openIndex;
    nextPageNumber = 0;
    LOG_DBG("ERS", "No resume record, opening content start at spine %d (page 0)", openIndex);
  }

  // Save current epub as last opened epub and add to recent books
  APP_STATE.openEpubPath = epub->getPath();
  APP_STATE.saveToFile();
  RECENT_BOOKS.addBook(epub->getPath(), epub->getTitle(), epub->getAuthor(), epub->getThumbBmpPath());
  // [2026-11-24 撤回] 曾在此处同步生成首页封面缩略图(方案A), 真机实测大封面 JPEG 解码+写 SD
  //   超过 5s TWDT 窗口 → loopTask 被 abort 直接重启(2026-11-24 盗墓笔记 EPUB 实测)。
  //   整体撤回首页真实封面功能; 若将来重做, 必须走"分片+喂狗"(MyFonts scanTick 同款)或
  //   独立低优先级任务, 严禁在 onEnter/loop 单拍内同步跑完整解码。

  loadCachedBookmarks();

  // Trigger first update
  requestUpdate();
}

void EpubReaderActivity::onExit() {
  // [2026-11-23 用户指令"深色只影响阅读页"] 退出阅读器恢复全局白底黑字: 反色只允许作用于
  //   阅读会话(开关本身持久化在 SETTINGS.readerDarkMode, 下次进书按开关重新应用)。
  display.setInverted(false);

  // [2026-11-26 本书样式] 第一时间清整套本书排版 RAM 覆盖: 退出后首页/其它界面经 CJK miss
  //   钩子或 needsHomeReload 触发的任何 ensureLoaded 都必须解析到【全局】—— 覆盖是阅读
  //   会话级的, 绝不能泄漏到阅读器之外。sidecar(bookstyle.bin)不动, 下次进书重读。
  // [2026-11-26 用户指令"阅读器字体和界面字体一致时不用卸载"] 记住本次会话是否用了
  //   本书专属字体: 没用的话, 且当前实例正好是全局 14pt, 退出时可保留该实例给 home 复用
  //   (省一次 SD 读 + 一轮卸载/装载)。必须在清 bookStyle 之前取。
  //   [2026-11-26 默认配置] 判据收紧为"本书字体与全局字体不同": 默认配置用的就是
  //   全局那套中文字体(家族名相同), 此时退出后可以保留 14pt 实例给 home 复用
  //   (省一次 SD 读 + 一轮卸载/装载); 只有本书真换了字体家族才必须卸载。
  const bool usedBookFont = (SETTINGS.bookStyle.active && SETTINGS.bookStyle.family[0] != '\0' &&
                              strcmp(SETTINGS.bookStyle.family, SETTINGS.sdFontFamilyName) != 0);
  SETTINGS.bookStyle = CrossPointSettings::BookStyleOverride{};

  // [2026-09-23 改] setBookProgress 的 pages/totalPage 必须为"全书"而非"当前章节"。
  //   EPUB 没有原生全书总页数(进度是按字节比例算的, 非页码), 故用全书进度百分比表达:
  //     epubPages   = 全书进度%(四舍五入), 即读到全书的百分之几;
  //     epubTotal   = 100(满值)。
  //   全书进度由 epub->calculateProgress(spineIndex, 章内进度比例) 给出(返回值 0..1)。
  //   例: 读到全书 37.4% → pages=37, totalPage=100; 云端据此显示"已读 37/100"。
  //   必须在此处(epub/section 仍有效时)取, 下方 teardown 会释放它们。
  const float chapterFrac = (section && section->estimatedTotalPages() > 0)
                                ? static_cast<float>(section->currentPage) /
                                      static_cast<float>(section->estimatedTotalPages())
                                : 0.0f;
  const float bookFrac = epub ? epub->calculateProgress(currentSpineIndex, chapterFrac) : 0.0f;
  const int epubPages = clampPercent(static_cast<int>(bookFrac * 100.0f + 0.5f));  // 全书进度% [0,100]
  const int epubTotal = 100;                                                          // 全书进度满值=100
  Activity::onExit();

  // [2026-11-07 每次退出都 silentRestart] 下方 onExit 尾段无条件 silentRestart(ESP.restart),
  //   不再尝试 ensurePrevFrameBuffer 回收。此处 setBaselessMode(false) 仅清标志, 让
  //   silentRestart 内 blackFlashBeforeRestart 的 displayBuffer 走非 baseless 路径(GC);
  //   重启后开机 setupDisplayAndFonts 从控制器 RST+全初始化干净态重建, 等同 reflash 清屏。
  // 作用: display.setBlackBaseMode(false) —— [2026-11-07 黑基准差分] 先退出黑基模式:
  //   恢复驱动"prev==nullptr 时写全白 old RAM"的默认语义(否则重启前最后一次 displayBuffer
  //   仍跳过 0x10, 黑基准残留到重启)。必须在 setBaselessMode(false)【之前】调用(顺序与
  //   onEnter 相反: 进入 = baseless → 黑基; 退出 = 黑基 → baseless)。
#ifndef FLASH_SOFT_DU
  // [2026-11-10 黑基常开化] FLASH_SOFT_DU 下黑基为全局默认, 退出【不关】: 重启前的
  //   blackFlashBeforeRestart 推屏走黑基分支(GC 强驱黑画布, 黑闪效果不变), 重启后 begin()
  //   重新常开使能 —— 关闭反而会让该帧走常规路径凭空 ensure 分配 52KB(重启即弃)。
  display.setBlackBaseMode(false);
#endif
  // 作用: display.setBaselessMode(false) —— 退出无基准模式(清标志)。
  display.setBaselessMode(false);

  // The extractor holds a raw pointer to this activity's epub; drop it before
  // the activity (and the shared_ptr) goes away.
  ImageBlock::setExtractor(nullptr, nullptr);

  // [2026-10-12 全局方向] 不再强制恢复 Portrait: 退出阅读器后保持 SETTINGS.orientation
  //   (全局方向, 主页/设置等所有界面同向渲染; 开机时 main.cpp setup 后已统一应用)。
  ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);

  APP_STATE.readerActivityLoadCount = 0;
  APP_STATE.saveToFile();

  // Leaving mid-footnote loses the in-RAM return stack on deep sleep; persist the
  // pre-footnote position so the book reopens at the link origin, not the footnote.
  if (footnoteDepth > 0 && epub) {
    const SavedPosition& origin = savedPositions[0];
    saveProgress(origin.spineIndex, origin.pageNumber, 0);
  }

  // [2026-10-19] 落盘本次会话阅读时长(与 TxtReaderActivity 同范式): 累计 + 会话增量。
  //   必须在 epub.reset() 之前 —— getCachePath() 依赖 epub 对象。
  if (epub) {
    const uint32_t sessionSec = (millis() - sessionStartMs_) / 1000;
    saveReadingSeconds(readingSecondsTotal_ + sessionSec);
  }

  // 记录续开路径(静默重启恢复"上一界面"用): 取本书实际位置。读完移入 /read 则用新路径,
  // 移动失败则退回原路径(否则 reopen 路由会因路径不存在而回主页)。取完再释放 epub, 避免悬空。
  std::string exitPath = epub ? epub->getPath() : "";
  // [2026-09-24] 在 epub.reset() 之前抓取书名(供下方同步上报经 setBookProgress 的 book_name 透传);
  //   重置后再取会悬空。getTitle() 取不到时回退为空串(不强制文件名)。
  std::string bookTitle = epub ? epub->getTitle() : "";

  // 释放大块内存(epub / section / SD 字体缓存)腾出堆, 供下方同步上报的 Wi-Fi+TLS 握手使用:
  // 上传跑在 TaskWorker 线程, 但主循环阻塞等待期间不能让堆被本会话占满(否则 wolfSSL 握手易 OOM)。
  if (pendingReadFolderMove && epub) {
    const std::string srcPath = epub->getPath();
    const std::string oldCachePath = epub->getCachePath();
    const std::string dstPath = buildReadFolderDestination(srcPath);
    epub.reset();  // release the Epub (and any open handles) before renaming on the SD card
    moveFinishedBookToReadFolder(srcPath, dstPath, oldCachePath);
    // 移动成功则续开到新位置; 失败(文件仍在原处)则退回原路径。
    exitPath = Storage.exists(dstPath.c_str()) ? dstPath : srcPath;
  } else {
    epub.reset();
  }
  section.reset();
  renderer.releaseSdCardFontCaches(true);  // [2026-11-03 Fix A] 退出强制收割墓碑, free/largest 立即回弹

  // [2026-11-11 空闲全卸载] 用户指令: 退出阅读器后不保留任何 SD 字体驻留 —— 字形缓存/
  //   advance 表/码点区间表(~12KB)/kern·lig 类表/常驻 .cpfont 句柄全部释放, largest 回弹
  //   到进书前水平(原先跨会话驻留 ~10-20KB 元数据把最大连续块从 83.9KB 切到 ~67.9KB)。
  //   unloadForIdle 先把 advance 表落盘再整体卸载 + 强制收割墓碑; 内部对"无 SD 字族"no-op
  //   (保住 boot 期注册的 flash fallback)。重载路径: ①进书 ReaderActivity::onEnter 的
  //   ensureLoaded(); ②界面动态中文 GfxRenderer CJK miss 钩子惰性重载; ③固定中文 UI 文案
  //   走 flash 烘焙字体(候选①), 卸载零影响。此处仍持有 RenderLock(exitActivity 持锁调
  //   onExit) → delete + 强制收割零 UAF; 此后 SAVING/跳转 toast 走 flash 字体不受影响。
  sdFontSystem.unloadForIdle(renderer, /*keepUiInstanceIfSame=*/!usedBookFont);

  // [2026-09-23 改造] 退出 EPUB: 先弹"正在跳转"toast, 再**同步**等 setBookProgress 返回(成功或失败),
  // 上报完成后静默重启恢复上一界面(reopenType==7 回文件浏览器定位本书目录 / 从最近阅读打开则 reopenType==8 回最近阅读界面 / 其它入口 reopenType==9 回主页)。不再异步执行。
  //   仅当确实需要上报(计时器在跑 + bookId 纯数字, 即云端书/数字目录)才走此路径;
  //   本地书/非数字目录无需上报 → 走下方正常退出(ActivityManager 切走时由 clearToBlack 过渡)。
  //   上方已释放堆, 此刻拥有最大可用堆, wolfSSL 握手不易 OOM。
  if (ReadProgressReporter::shouldReportReadingProgress(epubPages, epubTotal)) {
    // 软重启全程 ~2s 且期间屏幕保留旧画面, 先明示"正在保存状态"避免用户以为按键无响应/死机。
    GUI.drawPopup(renderer, tr(STR_SAVING_STATUS));  // 自行刷屏, 叠加"正在保存状态"提示框
    delay(500);                                // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s), 保证 toast 真实上屏可见

#ifdef FLASH_SOFT_DU
    // [2026-11-10 黑基常开模式免重启] 用户指令: FLASH_SOFT_DU 下 EPUB 退出不再静默重启。
    //   黑基差分每帧结构性清残影, baseless 白刷会话的"残影固化"前提不复存在; 退出去向由
    //   ReaderUtils::handleBackNavigation(Back 按下时)直接路由(文件浏览器/最近阅读), 与
    //   reopenType 重启路由同构 —— 重启本身成为纯多余的黑闪+等待。本分支照常完成阻塞上报,
    //   但【不释放活动帧缓冲、不写 reopen 记录、不重启】, 返回后由 ActivityManager 的正常
    //   出栈流程进入目标界面(其 render 会 clearScreen+整页重绘, 盖掉本 toast)。
    //   不释放缓冲的原因: 不重启则后续界面还要用帧缓冲绘制(releaseBuffers 后 getFrameBuffer()
    //   为 null, 目标页 render 会画到空指针); 堆方面 _prevFb(52KB)在黑基模式下已退休, TLS
    //   握手头寸比旧设计更宽裕。
    ReadProgressReporter::stopAndReportReadingProgressBlocking(epubPages, epubTotal, bookTitle);  // 阻塞等结果(成功/失败均返回)
    return;                                    // 上报完成, 交回正常退出流程(不重启)
#endif

    // [2026-10-31 修复③ · 接续 F2] 阻塞上报的 Wi-Fi+TLS 握手需要大块连续堆。F2 把 _prevFb(52KB) 释放
    //   提前到 onEnter(setBaselessMode(true)), 故此刻 _prevFb 早已是 null —— 下方原 releasePrevFrameBuffer()
    //   在此是幂等 no-op, 根本没腾出那 52KB; 而阅读会话期间堆分配器把刚释放的 52KB 空洞反复切小
    //   (字形缓存/构建工作集), 到上报时 largest 仅 ~6KB → 握手 OOM 失败(用户实测 log)。
    //   修复: 改为释放【活动帧缓冲 frameBuffer0】(52KB, 与已释放的 _prevFb 空洞相邻 → 合并为 ~104KB 连续块),
    //   给 TLS 握手腾出干净大块。releaseBuffers() 是公开 API: 释放后到 silentRestart() 之间不再做任何
    //   displayBuffer(下方"正在跳转"toast 因 framebufferReady()==false 跳过, 黑闪分支因 getFrameBuffer()==null
    //   自动跳过), 面板保留最后画面, 显示在下一次 boot 由 begin() 重建。
    display.releaseBuffers();                   // 释放 52KB 活动帧缓冲(合并 _prevFb 空洞 → ~104KB 连续), 给上报腾堆

    ReadProgressReporter::stopAndReportReadingProgressBlocking(epubPages, epubTotal, bookTitle);  // 阻塞等结果(成功/失败均返回)
    // [2026-09-24] 记住"上一级界面": 从最近阅读打开→type=8 回最近阅读; 从文件浏览器打开→type=7 回文件浏览器;
    //   其它入口(Home 继续阅读挂件 / PhonePush / Web / KOReader 同步)→type=9 回主页(而非错误地跳 sdcard)。reopenType 由 goToReader 注入的来源标记决定。
    //   [2026-10-23] 映射集中到 ActivityManager::readerReopenType(): 选择器来源→10, 列表来源→8, 文件浏览器→7, 其它→9。
    const uint8_t reopenType = activityManager.readerReopenType();
    NvsStore::instance().setReopenFile(reopenType, exitPath);  // type=7/8/9/10: 重启后回文件浏览器 / 最近阅读列表 / 最近阅读选择器 / 主页
    // [2026-10-31 修复③] 上方 releaseBuffers() 已释放活动帧缓冲 → getFrameBuffer()==nullptr, 此 toast 跳过
    //   (屏幕仍显示上方"正在保存状态"toast), 避免对 null 帧缓冲绘制崩溃; 面板最后画面由 silentRestart 重建。
    if (display.getFrameBuffer() != nullptr) {
      GUI.drawPopup(renderer, tr(STR_JUMPING));
      delay(1200);  // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏可见
    }
    // [2026-11-02] 重启前真·黑刷已集中到 silentRestart()/silentRestartToReader() 内的 blackFlashBeforeRestart(), 此处删除避免双黑闪(~1.7s)。

    silentRestart();                           // 软重启(整理堆碎片) → 重启后路由按 reopenType(7/8/9)回上一界面(文件浏览器/最近阅读/主页)
    return;                                    // ESP.restart() 为硬复位, 此处仅防御性收尾
  }

  // [2026-09-24] 周期内非首次阅读(或特征码无效)也需推进 NVS 计数, 否则 5 周期永远卡在 skip 态,
  //   后续阅读再也不会触发上报; 仅推进计数、不连网(详见 ReadProgressReporter::consumeReadSlotIfActive)。
  ReadProgressReporter::consumeReadSlotIfActive();

#ifdef FLASH_SOFT_DU
  // [2026-11-10 黑基常开模式免重启] 用户指令: FLASH_SOFT_DU 下退出不静默重启。去向已由
  //   ReaderUtils::handleBackNavigation(Back 按下时)直接路由(与本函数 reopenType 路由同构),
  //   此处直接返回, ActivityManager 正常出栈 → 目标界面 render 整页重绘(黑基差分无残影)。
  return;
#endif

  // [2026-11-07 用户指令: 每次退出都静默重启] 取消 ensurePrevFrameBuffer 回收逻辑。
  //   baseless 白刷会话累积 seat, 暖退出 GC/GC_DEEP 都清不干净 → Home DU 差分固化残影
  //   (用户实测: 退出回主界面有字残影, reflash 才消失)。改为无条件 silentRestart: 重启
  //   后按 reopenType 回上一界面, 开机 setupDisplayAndFonts 做 RST + 全初始化 + 首帧 GC,
  //   从控制器复位后的干净态出发 = 等同 reflash 的清屏效果。代价 = 退出过场 ~2-3s
  //   (drawPopup toast + blackFlashBeforeRestart GC ~880ms + ESP 重启 + 开机首帧 GC)。
  //   睡眠路径安全: silentRestart() 内部有 deepSleepInProgress 守卫, 深睡时 no-op。
  const uint8_t reopenType = activityManager.readerReopenType();
  NvsStore::instance().setReopenFile(reopenType, exitPath);  // type=7/8/9/10: 回文件浏览器/最近阅读/选择器/主页
  GUI.drawPopup(renderer, tr(STR_JUMPING));
  delay(1200);  // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s), 保证 toast 真实上屏可见再重启
  silentRestart();  // blackFlashBeforeRestart(GC 黑刷 ~880ms) + ESP.restart(); 不返回
}

void EpubReaderActivity::openReaderMenu() {
  // [2026-11-26 用户指令"阅读器里的所有界面都用文字设置里选的字体"] 不再临时换装全局字体:
  //   菜单/书签/章节/脚注等阅读器内部界面与正文同用"文字设置"里选的那本书的字体。
  //   原 swapToGlobalForMenu(卸载本书实例 + 装全局 14pt)已删除 —— 见 SdCardFontSystem 头文件说明。
  const int currentPage = section ? section->currentPage + 1 : 0;
  const int totalPages = section ? section->estimatedTotalPages() : 0;
  float bookProgress = 0.0f;
  if (epub->getBookSize() > 0 && section && section->estimatedTotalPages() > 0) {
    const float chapterProgress =
        static_cast<float>(section->currentPage) / static_cast<float>(section->estimatedTotalPages());
    bookProgress = epub->calculateProgress(currentSpineIndex, chapterProgress) * 100.0f;
  }
  const int bookProgressPercent = clampPercent(static_cast<int>(bookProgress + 0.5f));
  // [2026-10-19] 三列统计第一列 Time: 本书累计秒数 + 本次会话增量(与 TXT/PDF 菜单同源算法)。
  const uint32_t liveSeconds = readingSecondsTotal_ + (millis() - sessionStartMs_) / 1000;
  startActivityForResult(std::make_unique<EpubReaderMenuActivity>(
                             renderer, mappedInput, epub->getTitle(), liveSeconds, currentPage, totalPages,
                               bookProgressPercent, SETTINGS.orientation, SETTINGS.readerAutoTurnOption,
                               !currentPageFootnotes.empty(),
                               section ? section->isBuilding() : false),
                         [this](const ActivityResult& result) {
                           // Always apply orientation change even if the menu was cancelled
                           const auto& menu = std::get<MenuResult>(result.data);
                           applyOrientation(menu.orientation);
                           // 持久化自动翻页间隔(秒): 旧实现仅在菜单内存, 重进阅读即从"关"开始; 现落盘 NVS。
                           if (SETTINGS.readerAutoTurnOption != menu.pageTurnOption) {
                             SETTINGS.readerAutoTurnOption = menu.pageTurnOption;
                             SETTINGS.saveToFile();
                           }
                           toggleAutoPageTurn(menu.pageTurnOption);
                           // [2026-11-26 用户指令"阅读器里的所有界面都用文字设置里选的字体"]
                           //   不再有"菜单换装态"需要还原 —— 字库在整个阅读会话保持本书字体。
                           const auto menuAction = static_cast<EpubReaderMenuActivity::MenuAction>(menu.action);
                           if (!result.isCancelled) {
                             onReaderMenuConfirm(menuAction, menu.jumpPage);
                           }
                         });
}

bool EpubReaderActivity::buildTickHeapGate() {
  const size_t freeHeap = ESP.getFreeHeap();
  const size_t maxBlock = ESP.getMaxAllocHeap();
  // Below the floors: just wait. The tick is deferrable — page-turn transients
  // free up between turns and the tick retries every loop pass. Track the
  // paused state so skipLoopDelay() stops pinning the CPU at full speed while
  // no build work is actually happening (the gate can stay closed for a long
  // stretch if the retained build context itself holds the heap down).
  buildHeapPaused = freeHeap < BACKGROUND_BUILD_MIN_FREE_HEAP || maxBlock < BACKGROUND_BUILD_MIN_MAX_ALLOC;
  return !buildHeapPaused;
}

void EpubReaderActivity::showBuildPopup() {
  // Mid-build indexing popup: only during onEnter's blocking build-to-target phase
  // (buildPopupPending), at most once, and only when the framebuffer isn't on loan.
  // If it fires while the loan is active (e.g. the parser's size-based call during
  // startBuild), pending stays set and the deadline check retries after the loan.
  if (!buildPopupPending || !renderer.hasFrameBuffer()) return;
  // [2026-11-11 用户指令] 恢复 Indexing 提示(2026-11-07 曾按指令去掉; 因构建期零反馈导致
  //   "卡很久一动不动"无感知, 指令回调恢复)。TXT 同款轻量 toast: 主标题(Indexing)+耗时提示,
  //   e-ink 持久显示, 构建完成由 pagesUntilFullRefresh=1 + forceFullClearNext(GC 黑刷)清 ghost。
  const std::string indexingSub = GUI.indexingSubtitle(epub ? static_cast<size_t>(epub->getBookSize()) : 0);
  GUI.drawPopup(renderer, tr(STR_INDEXING), /*refresh=*/true, indexingSub.c_str());
  // [2026-11-16 用户指令·黑刷废除] 原 pagesUntilFullRefresh=1 + forceFullClearNext()(弹窗后
  //   首绘 GC 清 ghost)已删除: 黑基模式 old RAM(0x10)恒为常量黑, 正文首绘 DU 以黑为基准
  //   独立驱动每个像素, 弹窗文字被"黑→正文像素"自然擦除, 不存在 diff 时代的 ghost 前提。
  //   残影重饱和改由 main.cpp onPreRender 全局每 20 次操作黑刷承担(2026-11-19 周期 12→20)。
  buildPopupPending = false;
}

void EpubReaderActivity::openDictionaryWordSelect() {
  if (SETTINGS.dictionaryName[0] == '\0') {
    showDictionaryMessage = true;
    dictionaryMessageTime = millis();
    requestUpdate();
    return;
  }
  if (!section) return;
  auto page = section->loadPage(section->currentPage);
  if (!page) return;

  // Word geometry must match render(): viewable-area margins plus screen margin (+20 左右边距与 render 一致)。
  // [2026-11-23] 上边距同步 render() 的 kTextOuterMarginVertical(+10), 否则词典选词命中区整体偏 10px。
  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  // [2026-11-26 本书样式] 边距走生效值(与 render 同口径, 否则词典选词命中区错位)。
  const uint8_t dictEffMargin = SETTINGS.effScreenMargin();
  orientedMarginTop += dictEffMargin + 10;
  orientedMarginLeft += dictEffMargin + 20;

  startActivityForResult(std::make_unique<DictionaryWordSelectActivity>(renderer, mappedInput, std::move(page),
                                                                        orientedMarginLeft, orientedMarginTop),
                         [this](const ActivityResult&) { requestUpdate(); });
}

void EpubReaderActivity::loop() {
  if (!epub) {
    // Should never happen
    finish();
    return;
  }

  // [2026-11-07 用户指令] 整个阅读会话 baseless(onEnter 无条件 setBaselessMode(true)),
  //   _prevFb 全会话不在手; 阅读期恒白刷(周期 7 = 8 白 1 黑)。
  //   堆压力动态释放(原 tryPrevFbPressureRelease)仍是删除状态, 不恢复。

  // Idle glyph prewarm for the likely next page (currentPage + 1). The scan
  // pass draws nothing (FCM scan mode suppresses pixels), so the displayed
  // framebuffer is untouched; endScanAndPrewarm loads only glyphs not already
  // cached. Debounced past rapid page-flipping, one attempt per position, and
  // deferred while a render/build owns the CPU or the heap is at the render
  // floor. Cross-chapter prewarm is deliberately out of scope (next spine's
  // section isn't loaded).
  constexpr unsigned long IDLE_PREWARM_DEBOUNCE_MS = 400;
  if (section && !section->isBuilding() && !RenderLock::peek() && renderer.hasFrameBuffer() &&
      lastRenderCompleteMs != 0 && millis() - lastRenderCompleteMs > IDLE_PREWARM_DEBOUNCE_MS &&
      ESP.getFreeHeap() > RENDER_MIN_FREE_HEAP && ESP.getMaxAllocHeap() > BACKGROUND_BUILD_MIN_MAX_ALLOC &&
      (idlePrewarmSpine != currentSpineIndex || idlePrewarmPage != section->currentPage)) {
    RenderLock lock;  // the page table must not change under the scan
    // Re-check under the lock: peek() and acquisition are not atomic, so the render
    // task may have reset/replaced the section or moved the page in between.
    if (section && !section->isBuilding() &&
        (idlePrewarmSpine != currentSpineIndex || idlePrewarmPage != section->currentPage)) {
      idlePrewarmSpine = currentSpineIndex;
      idlePrewarmPage = section->currentPage;
      const int nextPage = section->currentPage + 1;
      if (nextPage < static_cast<int>(section->pageCount)) {
      if (const auto p = section->loadPage(nextPage)) {
        if (auto* fcm = renderer.getFontCacheManager()) {
          const auto t0 = millis();
          auto scope = fcm->createPrewarmScope();
          p->render(renderer, SETTINGS.getReaderFontId(), 0, 0);  // scan only, no pixels
          scope.endScanAndPrewarm();
          LOG_DBG("ERS", "Idle prewarm: page %d in %lums", nextPage, millis() - t0);
        }
        // [Tier1] 后台预解码下一页图片到 .pxc: 翻页即缓存命中(仅剩 e-ink 刷新),
        // 消除"首次读每页 7s"的解码卡顿。cacheOnly 路径完全不动帧缓冲, 不与上方字形预热冲突。
        // [2026-11-22 图片解码堆保命] 与 renderContents 同款: 堆 free < 64KB(PNG 需 60KB)时先释放
        //   字形缓存再解码, 防止 "Not enough heap for PNG decoder" → 插图空白。代价: 下一页首次
        //   渲染逐字重载(慢一次), 与插图失败相比可接受。
        static constexpr size_t kIdleDecodeFontCacheReleaseFloor = 64u * 1024u;
        if (ESP.getFreeHeap() < kIdleDecodeFontCacheReleaseFloor) {
          renderer.releaseSdCardFontCaches();
          LOG_INF("ERS", "Released SD font caches before idle image decode (free %uB < 64KB floor)",
                  static_cast<unsigned>(ESP.getFreeHeap()));
        }
        const auto tDec = millis();
        p->ensureImageCaches(renderer);
        LOG_DBG("ERS", "Idle predecode: page %d images in %lums", nextPage, millis() - tDec);
      }
      }
    }
  }

  // Lazily resume a partial's extension build once the reader nears its watermark. Far from
  // it the rebuild is all cost (whole-chapter re-layout from page 0) and no benefit this
  // session, so reopening a partial deliberately does NOT start it (see the deferral in
  // render()); crossing this margin is the signal that the reader will actually need pages
  // past the watermark soon. Uses the last render's viewport so pagination matches the
  // partial being extended.
  if (section && !section->isBuilding() && section->isPartial() && !RenderLock::peek() && buildViewportWidth > 0 &&
      !partialRebuildStartFailed &&
      section->currentPage + PARTIAL_REBUILD_START_MARGIN >= static_cast<int>(section->pageCount)) {
    RenderLock lock;
    // Reuse the last render's viewport so the extension paginates identically to the partial.
    const ReaderRenderSpec buildSpec = SETTINGS.readerRenderSpec(buildViewportWidth, buildViewportHeight);
    if (!section->startBuild(buildSpec)) {
      // Not fatal: the partial keeps serving its pages; crossing the watermark falls back to
      // the blocking extension in render(). Don't retry every tick.
      partialRebuildStartFailed = true;
      LOG_ERR("ERS", "Failed to start deferred partial extension build");
    } else {
      LOG_DBG("ERS", "Reader near partial watermark (%d/%d), resuming extension build", section->currentPage,
              section->pageCount);
    }
  }

  // Drive any in-progress incremental section build forward, off the page-turn critical path,
  // but only within a small window ahead of the reader: an unbounded build monopolized the
  // RenderLock and locked out page turns. The build follows the reader instead, and instant
  // reopen comes from suspendBuild() persisting the laid-out pages as a partial on exit.
  // Skip while the render mutex is busy so we never delay a pending render; re-check
  // isBuilding() under the lock since render() may have just finished it.
  // While extending a partial (rebuild from a previous session), pageCount is pinned at the
  // partial's watermark until the build catches up, so the window check would wrongly read
  // "far enough ahead" and stall the build at 0 pages -- then the first turn past the
  // watermark re-parses the whole chapter synchronously. Keep ticking until it finalizes.
  if (section && section->isBuilding() && !RenderLock::peek() &&
      (section->isPartial() || static_cast<int>(section->pageCount) < section->currentPage + BUILD_WINDOW_AHEAD) &&
      buildTickHeapGate()) {
    RenderLock lock;
    // Re-check under the lock: render() (which also holds the RenderLock) may have finalized the
    // build between the outer isBuilding() check and acquiring the lock here, in which case
    // buildSomeMore() would fail and wrongly reset the section. The heap gate must be re-read
    // too: a render that won the lock race can expand retained glyph buffers, invalidating the
    // pre-lock heap reading. cppcheck can't see the cross-task mutation, so it flags this as
    // always true.
    // cppcheck-suppress knownConditionTrueFalse
    if (section->isBuilding() && buildTickHeapGate()) {
      if (!section->buildSomeMore(BACKGROUND_BUILD_PAGES_PER_TICK)) {
        LOG_ERR("ERS", "Background section build failed");
        section.reset();
        // [2026-10-27 切页慢修复] 构建失败 → section.reset() 释放分页状态内存, 堆回弹,
        //   正是恢复 _prevFb 的窗口(若前台重构建曾把 ensure 打失败而挂起)。
        tryRestorePrevFb();
        requestUpdate();
      } else if (section->isBuildComplete()) {
        if (applyDeferredReposition()) {
          // The chapter re-paginated since the saved progress (settings changed): we now know the
          // real page count, so re-render at the remapped page. No-op for an unchanged resume.
          requestUpdate();
        }
        // [2026-10-27 切页慢修复] 构建完成 → finalize 释放了构建内存, 同样是恢复窗口。
        tryRestorePrevFb();
      }
    }
  }

  // End-of-Book screen reached (currentSpineIndex == spine count) means the book is
  // finished. Two independent finished-book features key off this same condition.
  const bool atEndOfBook = currentSpineIndex > 0 && currentSpineIndex >= epub->getSpineItemsCount();

  // Drop this book from the Recent Books list; if the reader then pages back into the book,
  // re-add it. So removal only sticks if the reader leaves while still on the End-of-Book
  // screen. Acts only on the transition (guarded by recentsEntryRemoved) — no per-frame writes.
  if (SETTINGS.removeReadBooksFromRecents) {
    if (atEndOfBook && !recentsEntryRemoved) {
      // Only treat the book as "removed by us" if it was actually in the list, so the
      // re-add branch below doesn't insert a book the feature never removed.
      recentsEntryRemoved = RECENT_BOOKS.removeByPath(epub->getPath());
    } else if (!atEndOfBook && recentsEntryRemoved) {
      // Re-add (goes to front of the list via addBook — accepted ordering side effect).
      RECENT_BOOKS.addBook(epub->getPath(), epub->getTitle(), epub->getAuthor(), epub->getThumbBmpPath());
      recentsEntryRemoved = false;
    }
  }

  // Arm the move here so ANY exit path (Back, Home, file browser) relocates the book into
  // /Read/ in onExit(); paging back off the end screen disarms it (book not actually
  // finished). If removeReadBooksFromRecents also fired, RecentBooksStore::updatePath in the
  // move path becomes a safe no-op since the entry was already removed.
  if (atEndOfBook) {
    pendingReadFolderMove = SETTINGS.moveFinishedToReadFolder && !isInReadFolder(epub->getPath());
  } else {
    pendingReadFolderMove = false;
  }

  const auto touch = ReaderUtils::detectTouchPageTurn(renderer, mappedInput);

  // [2026-11-13 e39p1_touch] 横滑翻页: 从左往右滑=上一页(prev) / 从右往左滑=下一页(next)。
  //   必须在下方 Back 判定(前台构建取消 / handleBackNavigation)之前判定 —— 左缘起手的右滑
  //   同时满足 wasBackGesture(返回手势), 不先拦截会把手势吞成"取消构建/退出阅读器"。
  //   本帧有横滑翻页时, 两处 Back 判定都要跳过(翻页优先, 退出仍可靠物理 Back 键)。
  const auto swipeTurn = ReaderUtils::detectSwipePageTurn(mappedInput);

  // [2026-11-14 e39p1_touch] 正文点按 = 确认键: 短按弹阅读菜单 / 取消自动翻页。
  // 作用: wasTapAsConfirm(false) —— 本帧一次干净屏幕点击折算成 Button::Confirm 短按;
  //       正文不画提示条(用户 2026-11-14 拍板), 全屏可点。End-of-book 建议菜单
  //       激活时排除(atEndOfBook), 那里由 EndOfBookOptions 自己接管输入。
  const bool tapAsConfirm = !atEndOfBook && mappedInput.wasTapAsConfirm();

  if (automaticPageTurnActive) {
    // [2026-11-13 e39p1_touch] 横滑翻页帧不吞: 同一次 swipe 会被 wasBackGesture() 合成
    // Back 释放沿, 若此处先消费就变成"取消自动翻页"而不是翻页(翻页优先)。
    // [2026-11-23 用户指令] 自动翻页期间短按 确认/取消: 【暂停】自动翻页并【立即执行按键原功能】
    //   (原实现只取消不执行, 用户要按两次才生效)。不 return, 落到下方正常按键处理:
    //   Confirm → openReaderMenu, Back → handleBackNavigation。
    // [2026-11-24 用户纠正"是暂停, 不是关闭"] 只停本会话计时翻页(automaticPageTurnActive=false),
    //   【不清】SETTINGS.readerAutoTurnOption、不落盘 —— 设置保持原间隔:
    //   · Confirm 进菜单后, 菜单返回时 toggleAutoPageTurn(原间隔) 自动恢复翻页;
    //   · Back 退出阅读, 下次开书按原间隔恢复;
    //   · 真想关闭去菜单把自动翻页设为"关"。
    //   触摸点按/菜单手势维持原"仅暂停"行为(用户指令只提了两个按键)。
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
        mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      automaticPageTurnActive = false;
    } else if (tapAsConfirm ||
               (!swipeTurn.prev && !swipeTurn.next &&
                ReaderUtils::isTouchMenuGesture(mappedInput))) {
      automaticPageTurnActive = false;
      // updates chapter title space to indicate page turn disabled
      requestUpdate();
      return;
    }

    if (!section) {
      requestUpdate();
      return;
    }

    // Skips page turn if renderingMutex is busy
    if (RenderLock::peek()) {
      lastPageTurnTime = millis();
      return;
    }

    if ((millis() - lastPageTurnTime) >= pageTurnDuration) {
      pageTurn(true);
      return;
    }
  }

  if (showBookmarkMessage && (millis() - bookmarkMessageTime) >= ReaderUtils::BOOKMARK_MESSAGE_DURATION_MS) {
    showBookmarkMessage = false;
    requestUpdate();
  }

  // [2026-11-13 用户指令] "已经是最后一页" toast 超时清除(与书签提示同窗口 2.5s), 清除后重绘页面。
  if (showLastPageMessage && (millis() - lastPageMessageTime) >= ReaderUtils::BOOKMARK_MESSAGE_DURATION_MS) {
    showLastPageMessage = false;
    requestUpdate();
  }

  if (showDictionaryMessage && (millis() - dictionaryMessageTime) >= ReaderUtils::BOOKMARK_MESSAGE_DURATION_MS) {
    showDictionaryMessage = false;
    requestUpdate();
  }

  // [2026-10-16] 截图成功 toast: 超时(与书签提示同窗口 2.5s)后清除并请求重绘
  if (showScreenshotToast && (millis() - screenshotToastTime) >= ReaderUtils::BOOKMARK_MESSAGE_DURATION_MS) {
    showScreenshotToast = false;
    requestUpdate();
  }

  // While the end screen suggestion menu is showing it owns Confirm/Back/navigation
  // input. Anything it doesn't handle (e.g. long-press Back to the file browser) falls
  // through to the regular handlers below; page turns are absorbed by the end-of-book
  // block. A Confirm release after a long-press function (bookmark/sync) fired is left
  // to the regular Confirm handler below, which consumes it via ignoreNextConfirmRelease.
  if (atEndOfBook && endOfBookOptions.menuActive() &&
      !(ignoreNextConfirmRelease && mappedInput.wasReleased(MappedInputManager::Button::Confirm))) {
    std::string openPath;
    switch (endOfBookOptions.handleMenuInput(mappedInput, &openPath)) {
      case EndOfBookOptions::Action::OpenBook:
        activityManager.goToReader(openPath);
        return;
      case EndOfBookOptions::Action::GoHome:
        onGoHome();
        return;
      case EndOfBookOptions::Action::LastPage:
        currentSpineIndex = std::max(epub->getSpineItemsCount() - 1, 0);
        nextPageNumber = 0;
        pendingPageJump = std::numeric_limits<uint16_t>::max();
        requestUpdate();
        return;
      case EndOfBookOptions::Action::Redraw:
        requestUpdate();
        return;
      case EndOfBookOptions::Action::None:
        break;
    }
  }

  // Enter reader menu activity on short-press Confirm or a downward swipe from the top edge. A long-press
  // that fired a bound function (bookmark or KOReader sync) sets ignoreNextConfirmRelease so the release
  // following the hold does not also open the menu.
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
      ReaderUtils::isTouchMenuGesture(mappedInput) || tapAsConfirm) {
    if (ignoreNextConfirmRelease) {
      ignoreNextConfirmRelease = false;
    } else {
      openReaderMenu();
    }
    // 屏幕点按只负责开菜单: 不再落进本帧的长按判定 / Back 导航 / 翻页, 避免一次点击
    // 既弹菜单又翻页(物理确认键路径保持原有的后续流程不变)。
    if (tapAsConfirm) return;
  }

  // Long-press Confirm runs the user-selected function (SETTINGS.longPressMenuFunction).
  if (mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
    switch (SETTINGS.longPressMenuFunction) {
      case CrossPointSettings::LP_MENU_BOOKMARK:
        // Hold ~0.4s drops a bookmark at the current page.
        if (mappedInput.getHeldTime() >= ReaderUtils::BOOKMARK_HOLD_MS && !showBookmarkMessage) {
          addBookmark();
          showBookmarkMessage = true;
          ignoreNextConfirmRelease = true;  // Prevent accidental menu open after adding bookmark
          bookmarkMessageTime = millis();
          requestUpdate();
        }
        break;
      case CrossPointSettings::LP_MENU_KOSYNC:
        // Hold ~1s launches KOReader sync. If sync can't run (no credentials stored), fall
        // through so the normal Confirm-release still opens the reader menu.
        if (mappedInput.getHeldTime() >= ReaderUtils::GO_HOME_MS) {
          if (launchKOReaderSync()) {
            ignoreNextConfirmRelease = true;  // sync launched or error shown; suppress menu open
            return;
          }
        }
        break;
      case CrossPointSettings::LP_MENU_DICTIONARY:
        // [2026-10-17] 字典查词(lookup)功能临时禁用: 长按 Confirm 的词典分支触发入口一并注释。
        //   选择 SETTINGS.longPressMenuFunction = LP_MENU_DICTIONARY 时, 长按 Confirm 不再进选词界面。
        //   恢复时取消下方 if 块注释即可(连同上方原注释一并恢复)。
        // Hold ~0.4s starts dictionary word selection on the current page.
        // if (mappedInput.getHeldTime() >= ReaderUtils::BOOKMARK_HOLD_MS && !showDictionaryMessage) {
        //   ignoreNextConfirmRelease = true;  // Prevent menu open on the release that follows
        //   openDictionaryWordSelect();
        //   return;
        // }
        break;
      case CrossPointSettings::LP_MENU_DISABLED:
      default:
        break;
    }
  }

  // Short press Back restores position when viewing a footnote (takes priority over navigation)
  // [2026-11-13 e39p1_touch] 横滑翻页帧跳过脚注返回(同一次 swipe 会被合成 Back)
  if (!swipeTurn.prev && !swipeTurn.next && footnoteDepth > 0 &&
      mappedInput.wasReleased(MappedInputManager::Button::Back) &&
      mappedInput.getHeldTime() < ReaderUtils::GO_BACK_OR_HOME_MS) {
    restoreSavedPosition();
    return;
  }

  // [2026-11-11 构建取消] 前台阻塞构建期间(render 任务持 renderingMutex 跑 chunk 循环),
  //   Back 键不走 handleBackNavigation —— 它取锁会阻塞到构建结束才生效, 起不到"中途逃出"
  //   作用。改为置取消标志, render() 构建循环在 chunk 边界消费(suspendBuild 落盘 partial +
  //   还原跳转前位置)。wasReleased 在条件里调用即消费本次按键事件。
  //   注: 百分比跳转的全量构建(createSectionFile, 无 chunk 边界)暂不可取消, 其弹窗已恢复可见。
  //   [2026-11-13 e39p1_touch] 横滑翻页帧跳过: 左缘右滑翻页不误触"取消构建"。
  if (foregroundBuildActive_ && !swipeTurn.prev && !swipeTurn.next &&
      mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    buildCancelRequested_ = true;
    LOG_INF("ERS", "Back during foreground build -> cancel requested");
    return;
  }

  // [2026-11-13 e39p1_touch] 横滑翻页帧跳过返回导航(翻页优先, 见上方 swipeTurn 注释)
  if (!swipeTurn.prev && !swipeTurn.next &&
      ReaderUtils::handleBackNavigation(mappedInput, activityManager, epub ? epub->getPath().c_str() : "",
                                        {this, [](void* ctx) { static_cast<EpubReaderActivity*>(ctx)->onGoHome(); }})) {
    return;
  }

  // auto [prevTriggered, nextTriggered] = ReaderUtils::detectPageTurn(mappedInput);

  // Handle short power button press for footnotes
  if (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FOOTNOTES &&
      mappedInput.wasReleased(MappedInputManager::Button::Power) &&
      !mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    if (footnoteDepth > 0) {
      restoreSavedPosition();
    } else {
      if (currentPageFootnotes.size() == 1) {
        navigateToHref(currentPageFootnotes[0].href, true);
      } else if (currentPageFootnotes.size() > 1) {
        startActivityForResult(
            std::make_unique<EpubReaderFootnotesActivity>(renderer, mappedInput, currentPageFootnotes),
            [this](const ActivityResult& result) {
              if (!result.isCancelled) {
                const auto& footnoteResult = std::get<FootnoteResult>(result.data);
                navigateToHref(footnoteResult.href, true);
              }
              requestUpdate();
            });
      }
    }
    return;
  }

  auto [prevTriggered, nextTriggered, fromTilt] = ReaderUtils::detectPageTurn(mappedInput);
  // [2026-11-13 e39p1_touch] 横滑翻页并入: 从左往右滑=prev / 从右往左滑=next(见 loop 前部 swipeTurn 注释)
  prevTriggered = prevTriggered || touch.prev || swipeTurn.prev;
  nextTriggered = nextTriggered || touch.next || swipeTurn.next;
  // [2026-08-19] 长按自动连翻: 按住方向键超延迟后每间隔自动翻一页(仅长按行为=关时启用, 与跳章/转屏互斥)
  {
    static ReaderUtils::AutoRepeatState s_autoRepeat;
    auto repeat = ReaderUtils::detectAutoRepeatPageTurn(mappedInput, s_autoRepeat);
    prevTriggered = prevTriggered || repeat.prev;
    nextTriggered = nextTriggered || repeat.next;
  }
  if (!prevTriggered && !nextTriggered) {
    return;
  }

  // At end of the book with no suggestion menu, forward button goes home and back
  // button returns to last page
  if (currentSpineIndex > 0 && currentSpineIndex >= epub->getSpineItemsCount()) {
    if (endOfBookOptions.menuActive()) {
      // Selection movement was handled above; absorb leftover page-turn triggers so
      // e.g. "previous" at the top of the list doesn't jump back into the book
      return;
    }
    if (nextTriggered) {
      onGoHome();
    } else {
      currentSpineIndex = epub->getSpineItemsCount() - 1;
      nextPageNumber = 0;
      pendingPageJump = std::numeric_limits<uint16_t>::max();
      requestUpdate();
    }
    return;
  }

  const unsigned long heldMs = (touch.prev || touch.next) ? touch.heldMs : mappedInput.getHeldTime();
  const bool longPress = !fromTilt && heldMs > ReaderUtils::SKIP_HOLD_MS;

  // Don't skip chapter after screenshot
  if (gpio.wasReleased(HalGPIO::BTN_POWER) && gpio.wasReleased(HalGPIO::BTN_DOWN)) {
    return;
  }

  if (longPress && SETTINGS.longPressButtonBehavior == SETTINGS.CHAPTER_SKIP) {
    if (!nextTriggered && section && section->currentPage > 0) {
      section->currentPage = 0;
      requestUpdate();
      return;
    }

    // [2026-11-13 用户指令] 最后一章长按"跳下一章": 与普通翻页同策略, 弹 toast 不再越界到 End-of-book 屏。
    if (nextTriggered && epub->getSpineItemsCount() > 0 && currentSpineIndex >= epub->getSpineItemsCount() - 1) {
      showLastPageMessage = true;
      lastPageMessageTime = millis();
      requestUpdate();
      return;
    }

    // We don't want to delete the section mid-render, so grab the semaphore
    {
      RenderLock lock(*this);
      nextPageNumber = 0;
      if (nextTriggered) {
        currentSpineIndex++;
      } else if (currentSpineIndex > 0) {
        currentSpineIndex--;
      }
      section.reset();
    }
    requestUpdate();
    return;
  }

  if (longPress && SETTINGS.longPressButtonBehavior == SETTINGS.ORIENTATION_CHANGE) {
    const uint8_t newOrientation =
        nextTriggered ? (SETTINGS.orientation - 1 + SETTINGS.ORIENTATION_COUNT) % SETTINGS.ORIENTATION_COUNT
                      : (SETTINGS.orientation + 1) % SETTINGS.ORIENTATION_COUNT;
    applyOrientation(newOrientation);
    requestUpdate();
    return;
  }

  // No current section, attempt to rerender the book
  if (!section) {
    requestUpdate();
    return;
  }

  if (prevTriggered) {
    pageTurn(false);
  } else {
    pageTurn(true);
  }
}

// Translate an absolute percent into a spine index plus a normalized position
// within that spine so we can jump after the section is loaded.
void EpubReaderActivity::jumpToPercent(int percent) {
  if (!epub) {
    return;
  }

  const size_t bookSize = epub->getBookSize();
  if (bookSize == 0) {
    return;
  }

  // Normalize input to 0-100 to avoid invalid jumps.
  percent = clampPercent(percent);

  // Convert percent into a byte-like absolute position across the spine sizes.
  // Use an overflow-safe computation: (bookSize / 100) * percent + (bookSize % 100) * percent / 100
  size_t targetSize =
      (bookSize / 100) * static_cast<size_t>(percent) + (bookSize % 100) * static_cast<size_t>(percent) / 100;
  if (percent >= 100) {
    // Ensure the final percent lands inside the last spine item.
    targetSize = bookSize - 1;
  }

  const int spineCount = epub->getSpineItemsCount();
  if (spineCount == 0) {
    return;
  }

  int targetSpineIndex = spineCount - 1;
  size_t prevCumulative = 0;

  for (int i = 0; i < spineCount; i++) {
    const size_t cumulative = epub->getCumulativeSpineItemSize(i);
    if (targetSize <= cumulative) {
      // Found the spine item containing the absolute position.
      targetSpineIndex = i;
      prevCumulative = (i > 0) ? epub->getCumulativeSpineItemSize(i - 1) : 0;
      break;
    }
  }

  const size_t cumulative = epub->getCumulativeSpineItemSize(targetSpineIndex);
  const size_t spineSize = (cumulative > prevCumulative) ? (cumulative - prevCumulative) : 0;
  // Store a normalized position within the spine so it can be applied once loaded.
  pendingSpineProgress =
      (spineSize == 0) ? 0.0f : static_cast<float>(targetSize - prevCumulative) / static_cast<float>(spineSize);
  if (pendingSpineProgress < 0.0f) {
    pendingSpineProgress = 0.0f;
  } else if (pendingSpineProgress > 1.0f) {
    pendingSpineProgress = 1.0f;
  }

  // Reset state so render() reloads and repositions on the target spine.
  {
    RenderLock lock(*this);
    currentSpineIndex = targetSpineIndex;
    nextPageNumber = 0;
    pendingPercentJump = true;
    section.reset();
  }
}

void EpubReaderActivity::onReaderMenuConfirm(EpubReaderMenuActivity::MenuAction action, int jumpPage) {
  auto progressChangeResultHandler = [this](const ActivityResult& result) {
    loadCachedBookmarks();
    // [2026-11-23 迭代18 用户指令] 书签页"返回上一级"回菜单页: 书签列表 Back(或空列表态 Back)
    // 传回取消结果时, 重开阅读菜单而不是直接落回正文页。正常打开书签(非取消)路径照旧跳转。
    if (result.isCancelled) {
      if (reopenMenuAfterBookmarksCancel_) {
        reopenMenuAfterBookmarksCancel_ = false;
        openReaderMenu();  // 书签页"返回上一级" → 重开阅读菜单
      }
      return;
    }
    reopenMenuAfterBookmarksCancel_ = false;  // 正常打开书签: 清除标记
    {
      const auto& sync = std::get<ProgressChangeResult>(result.data);
      int targetSpineIndex = sync.spineIndex;
      int targetPage = sync.page;
      const int activeTotalPages = section ? section->estimatedTotalPages() : 0;
      const bool cachedPageMatchesActiveSection = section && sync.totalPages > 0 &&
                                                  currentSpineIndex == sync.spineIndex && sync.page >= 0 &&
                                                  sync.page < sync.totalPages && activeTotalPages == sync.totalPages;

      if (!cachedPageMatchesActiveSection && sync.hasSavedProgress) {
        const int totalPages = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;
        // [2026-11-07 修复·书签跳不准] 书签里的 xpath 只到【章级】(如 /body/DocFragment[2]/body),
        //   ProgressMapper 只能解出"哪一章 + 章首页"(实机 log: "Chapter-start XPath ... -> spine=1
        //   page start" → "<- Progress: ... spine=1 page=0/51") → 走 xpath 兜底必然落在章节开头,
        //   与加书签时的位置脱节。
        //   书签本身已带精确的 (章, 章内页): computedSpineIndex + computedChapterProgress,
        //   经书签页 result.spineIndex/page/totalPages 传回(见 EpubReaderBookmarksActivity
        //   openBookmark, 仅在页序合法时才填) → 直接采用, 不再让 xpath 覆盖。
        //   仅当书签没有可用页序(老数据/字段缺失)时才退回 xpath 兜底。
        const bool hasBookmarkPage = sync.totalPages > 0 && sync.page >= 0 && sync.page < sync.totalPages;
        if (hasBookmarkPage) {
          targetSpineIndex = sync.spineIndex;
          targetPage = sync.page;
          LOG_DBG("ERS", "Bookmark jump: spine %d -> %d, page %d (bookmark chapter page, total %d)",
                  currentSpineIndex, targetSpineIndex, targetPage, sync.totalPages);
        } else {
          CrossPointPosition fallback =
              ProgressMapper::toCrossPoint(epub, {sync.xpath, sync.percentage}, renderer, currentSpineIndex, totalPages);
          targetSpineIndex = fallback.spineIndex;
          targetPage = fallback.pageNumber;
        }
      }

      if (currentSpineIndex != targetSpineIndex) {
        RenderLock lock(*this);
        currentSpineIndex = targetSpineIndex;
        nextPageNumber = targetPage;
        section.reset();
      } else if (section && section->currentPage != targetPage) {
        RenderLock lock(*this);
        const int clampedTargetPage = std::max(0, targetPage);
        section->currentPage = clampedTargetPage;
      } else if (!section) {
        nextPageNumber = targetPage;
      }
    }
  };

  switch (action) {
    case EpubReaderMenuActivity::MenuAction::SELECT_CHAPTER: {
      const int spineIdx = currentSpineIndex;
      const std::string path = epub->getPath();
      startActivityForResult(
          std::make_unique<EpubReaderChapterSelectionActivity>(renderer, mappedInput, epub, path, spineIdx),
          [this](const ActivityResult& result) {
            // [2026-11-26 用户指令"阅读器里的所有界面都用文字设置里选的字体"] 章节页与正文
            //   同字体, 关闭后无需还原字库。
            if (!result.isCancelled) {
              const auto& chapterResult = std::get<ChapterResult>(result.data);
              RenderLock lock(*this);

              currentSpineIndex = chapterResult.spineIndex;

              // If anchor is not empty, it will be used later to calculate the page number.
              pendingAnchor = chapterResult.anchor;

              // Otherwise page 0 will be used.
              nextPageNumber = 0;

              section.reset();
              // [2026-10-27 选章修复] 标记"本次为选章跳转": render() 据此在构建期无条件释放 _prevFb
              //   (52KB), 构建完成后静默重启回本书该页(见 render() 内的 chapterJumpPending_ 处理)。
              //   仅 SELECT_CHAPTER 置位; 脚注/百分比跳转不触发选章专属的释放+重启路径。
              chapterJumpPending_ = true;
            }
          });
      break;
    }
    case EpubReaderMenuActivity::MenuAction::FOOTNOTES: {
      startActivityForResult(std::make_unique<EpubReaderFootnotesActivity>(renderer, mappedInput, currentPageFootnotes),
                             [this](const ActivityResult& result) {
                               // [2026-11-26 用户指令"阅读器里的所有界面都用文字设置里选的字体"]
                               //   脚注页与正文同字体, 关闭后无需还原字库。
                               if (!result.isCancelled) {
                                 const auto& footnoteResult = std::get<FootnoteResult>(result.data);
                                 navigateToHref(footnoteResult.href, true);
                               }
                               requestUpdate();
                             });
      break;
    }
    case EpubReaderMenuActivity::MenuAction::GO_TO_PAGE: {
      // [2026-11-11 用户指令] 跳转入口从"整书百分比滑条"(原 GO_TO_PERCENT →
      //   EpubReaderPercentSelectionActivity → jumpToPercent)改为与 TXT 阅读器同款的
      //   PageJumpPopup 数字页码输入(弹窗在菜单内完成, 见 EpubReaderMenuActivity.cpp
      //   activateSelected 的 GO_TO_PAGE 分支), 且【范围仅当前章节】: 菜单回传的 jumpPage
      //   是 1-based 章内显示页(1..estimatedTotalPages), 不做整书跳转。
      if (!section || jumpPage < 1) {
        break;  // 无已加载章节(极端)/无页码 → 无动作
      }
      // 1-based 显示页 → 0-based 章内落点, 钳到 [0, estimatedTotalPages-1]。
      //   estimatedTotalPages = 章节定稿后的精确页数 / 构建中为字节比例估算的最优已知值。
      const int chapterTotalPages = section->estimatedTotalPages();
      int target = jumpPage - 1;
      if (target > chapterTotalPages - 1) {
        target = chapterTotalPages - 1;
      }
      if (target < 0) {
        target = 0;
      }
      if (target < static_cast<int>(section->pageCount)) {
        // 目标页在已构建/已落盘水位之内(pageCount = 可读页数): 直接定位, 下一帧 render 按
        // currentPage 出页 —— 与 pageTurn 的 section->currentPage 直写同款, 无需重载章节。
        {
          RenderLock lock(*this);
          section->currentPage = target;
          nextPageNumber = target;
        }
        requestUpdate();
      } else {
        // 目标在水位之外(partial 大章节 / 后台构建尚未建到): 复用 pendingPageJump 协作路径
        // —— reset 后 render 重建/续建 section, 1677 的 build-to-target 循环(目标页未建时)与
        // 1791 的水位线同步扩页会把章节建到目标页, 1706 的 pendingPageJump 消费点落位。
        {
          RenderLock lock(*this);
          pendingPageJump = static_cast<uint16_t>(target);
          nextPageNumber = target;
          section.reset();
        }
        requestUpdate();
      }
      break;
    }
    // [2026-10-17] 字典查词(lookup)功能临时禁用: 注释掉触发入口, 阅读页菜单不再进查词。
    //   DictionaryWordSelectActivity / DictionaryDefinitionActivity / openDictionaryWordSelect() 本体均保留,
    //   仅屏蔽"菜单 → DICTIONARY"这一触发路径。恢复时取消下方注释即可。
    // case EpubReaderMenuActivity::MenuAction::DICTIONARY: {
    //   openDictionaryWordSelect();
    //   break;
    // }
    // [2026-09-08] DISPLAY_QR 菜单项已移除(QR 展示功能下线), case 分支一并删除。
    case EpubReaderMenuActivity::MenuAction::GO_HOME: {
      onGoHome();
      return;
    }
    case EpubReaderMenuActivity::MenuAction::DELETE_CACHE: {
      {
        RenderLock lock(*this);
        if (epub && section) {
          uint16_t backupSpine = currentSpineIndex;
          uint16_t backupPage = section->currentPage;
          uint16_t backupPageCount = section->pageCount;
          section.reset();
          epub->clearCache();
          epub->setupCacheDir();
          if (!saveProgress(backupSpine, backupPage, backupPageCount)) {
            LOG_ERR("ERS", "Failed to save progress before cache clear");
          }
        }
      }
      onGoHome();
      return;
    }
    case EpubReaderMenuActivity::MenuAction::SCREENSHOT: {
      {
        RenderLock lock(*this);
        pendingScreenshot = true;
      }
      requestUpdate();
      break;
    }
    // [2026-09-08] SYNC 菜单项已移除; KOReader 同步仍可经长按 Confirm(LP_MENU_KOSYNC)触发,
    //   launchKOReaderSync() 保留。
    case EpubReaderMenuActivity::MenuAction::BOOKMARKS: {
      // [2026-11-23 迭代18 用户指令] 标记"从菜单进入书签列表": 列表 Back 取消时重开菜单
      //   (见 progressChangeResultHandler 顶部的取消分支)。
      reopenMenuAfterBookmarksCancel_ = true;
      startActivityForResult(
          std::make_unique<EpubReaderBookmarksActivity>(renderer, mappedInput, epub, epub->getPath()),
          progressChangeResultHandler);
      break;
    }
    case EpubReaderMenuActivity::MenuAction::TOGGLE_BOOKMARK: {
      addBookmark();
      break;
    }
    // [2026-11-26 用户指令] BOOK_FONT("本书字体")菜单项已并入文字设置面板的"字体" tab
    //   (面板传 bookStyle+cachePath, 字体 tab 即原 Book 模式 MyFontsActivity 的能力),
    //   阅读菜单不再单列此项。MyFontsActivity 的 Book 分支保留但当前无入口。
    case EpubReaderMenuActivity::MenuAction::TEXT_SETTINGS: {
      // [2026-11-25 用户指令] 文字设置面板(Kindle 式: 大小/版式)。面板内只持 SETTINGS 快照,
      //   Back 退出时逐项 diff, 有变化才写 SETTINGS+saveToFile 并回传 layoutChanged=true。
      //   此时保页号重排: 记下当前章内页 → section.reset(), render 重建同一 spine; 章节 .bin
      //   头部校验(fontId/lineCompression/viewport, Section.cpp)不匹配自动失效重建, 无需手工清缓存。
      //   取消/无变化 → layoutChanged=false, 零重排零落盘。
      // [2026-11-26 本书样式] 传入 SETTINGS.bookStyle 地址 + 本书缓存目录: 本书有样式
      //   档案(bookStyle.active)时面板快照源/回写目标/字号目标整体切到本书记录, 提交写
      //   bookstyle.bin(不动全局/NVS); 无档案的书仍走全局行为。bookCachePath 传 .c_str()
      //   安全: 面板 ctor 即拷入自身 std::string。
      startActivityForResult(
          std::make_unique<TextSettingsPanelActivity>(renderer, mappedInput, &sdFontSystem.registry(),
                                                      &SETTINGS.bookStyle,
                                                      epub->getCachePath().c_str()),
          [this](const ActivityResult& result) {
            if (!result.isCancelled && std::get<TextSettingsResult>(result.data).layoutChanged) {
              RenderLock lock(*this);
              if (section) {
                nextPageNumber = section->currentPage;  // 保页号: 重排后停在同一页码
              }
              // [2026-11-25 v5.1 用户指令"返回弹吐司提示正在重新索引, 索引结束回到阅读页"] 设置
              //   变更后的章节重建此前零提示(HTML 已缓存 + 浅落点页时 showPopup 门槛不触发),
              //   数秒同步构建期间画面静止 = 被感知为"卡死"。改为: Back 落地瞬间先推屏持久
              //   "正在索引" toast(本 handler 跑在 loop 任务, RenderLock 防 render 任务并发画),
              //   再 reset 章节; 重建分支按 settingsRelayoutRebuild_ 强制续接 INDEXING 弹窗,
              //   建完落正文 —— 全程有反馈。
              renderer.clearScreen();
              GUI.drawPopup(renderer, tr(STR_INDEXING), /*refresh=*/true);
              section.reset();
              settingsRelayoutRebuild_ = true;
            }
            requestUpdate();
          });
      break;
    }
  }
}

bool EpubReaderActivity::launchKOReaderSync() {
  if (!KOREADER_STORE.hasCredentials()) return false;  // no-op: nothing to launch

  const int currentPage = section ? section->currentPage : nextPageNumber;
  const int totalPages = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;
  std::optional<uint16_t> paragraphIndex;
  if (section && currentPage >= 0 && currentPage < section->pageCount) {
    const uint16_t paragraphPage =
        currentPage > 0 ? static_cast<uint16_t>(currentPage - 1) : static_cast<uint16_t>(currentPage);
    if (const auto pIdx = section->getParagraphIndexForPage(paragraphPage)) {
      paragraphIndex = *pIdx;
    }
  }

  // Pre-compute local KO position and chapter name while Epub is still in RAM.
  CrossPointPosition localPos = getCurrentPosition();
  SavedProgressPosition localKoPos = ProgressMapper::toSavedProgress(epub, localPos);
  const int tocIdx = epub->getTocIndexForSpineIndex(currentSpineIndex);
  std::string localChapterName = (tocIdx >= 0) ? epub->getTocItem(tocIdx).title : "";
  const std::string savedEpubPath = epub->getPath();

  // Persist current position so the reader resumes at the right page on return.
  // goToReader() depends on this file, so abort the sync if the write fails.
  if (!saveProgress(currentSpineIndex, currentPage, totalPages)) {
    LOG_ERR("KOSync", "Aborting sync because current progress could not be saved");
    pendingSyncSaveError = true;
    requestUpdate();
    return true;  // acted: surfaced a save error to the user
  }

  // Release Epub and Section to free ~65KB RAM for the TLS handshake.
  LOG_DBG("KOSync", "Releasing epub for sync (heap before: %u)", (unsigned)ESP.getFreeHeap());
  {
    RenderLock lock(*this);
    if (section) {
      nextPageNumber = section->currentPage;
    }
    // The image extractor holds a raw pointer into this epub (see onEnter);
    // clear it before the early release, mirroring onExit(), or a later image
    // render would call through a dangling context.
    ImageBlock::setExtractor(nullptr, nullptr);
    section.reset();
    epub.reset();
  }
  LOG_DBG("KOSync", "Epub released (heap after: %u)", (unsigned)ESP.getFreeHeap());

  activityManager.replaceActivity(std::make_unique<KOReaderSyncActivity>(
      renderer, mappedInput, savedEpubPath, currentSpineIndex, currentPage, totalPages, std::move(localKoPos),
      std::move(localChapterName), paragraphIndex));
  return true;  // acted: launched the sync activity
}

void EpubReaderActivity::applyOrientation(const uint8_t orientation) {
  // No-op if the selected orientation matches current settings.
  if (SETTINGS.orientation == orientation) {
    return;
  }

  // Preserve current reading position so we can restore after reflow.
  {
    RenderLock lock(*this);
    if (section) {
      cachedSpineIndex = currentSpineIndex;
      cachedChapterTotalPageCount = section->pageCount;
      nextPageNumber = section->currentPage;
    }

    // Persist the selection so the reader keeps the new orientation on next launch.
    SETTINGS.orientation = orientation;
    SETTINGS.saveToFile();

    // Update renderer orientation to match the new logical coordinate system.
    ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);

    // Reset section to force re-layout in the new orientation.
    section.reset();
  }
}

void EpubReaderActivity::toggleAutoPageTurn(const uint8_t seconds) {
  // seconds=0 → 关闭自动翻页; 否则每隔 seconds 秒翻一页(范围 2..60, 越界视为关闭)。
  if (seconds == 0 || seconds > 60) {
    automaticPageTurnActive = false;
    return;
  }

  lastPageTurnTime = millis();
  // 间隔秒数直接转为毫秒(不再经"每分钟页数"映射)。
  pageTurnDuration = static_cast<unsigned long>(seconds) * 1000UL;
  automaticPageTurnActive = true;

  const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();
  // resets cached section so that space is reserved for auto page turn indicator when None or progress bar only
  if (statusBarHeight == 0 || statusBarHeight == UITheme::getInstance().getProgressBarHeight()) {
    // Preserve current reading position so we can restore after reflow.
    RenderLock lock(*this);
    if (section) {
      cachedSpineIndex = currentSpineIndex;
      cachedChapterTotalPageCount = section->pageCount;
      nextPageNumber = section->currentPage;
    }
    section.reset();
  }
}

void EpubReaderActivity::pageTurn(bool isForwardTurn) {
  // [2026-11-16 链式跨章防护] 上一跳的跨章还没落地时, 吞掉本次翻页请求。
  //   【作用】判定"跨章跳转是否仍在途中": 选章跳转未落地(chapterJumpPending_), 或
  //   向后跨章的"上一章末页"哨兵(pendingPageJump=UINT16_MAX)还没被 render 的构建
  //   完成分支消费(:1850)。
  //   【背景】向后跨章落地 = pendingPageJump=MAX + section.reset(); 哨兵要等新章
  //   render 整章构建完成后才消费(baseless 无缓存时构建 1~2.5s)。这个窗口里
  //   currentPage 停在 0 —— 任何再来的翻页触发(按住方向键的 auto-repeat 连翻 /
  //   触摸横滑 / 摇一摇, 触发源集合见 ReaderUtils::detectPageTurn)都会命中跨章分支,
  //   再 spine-- 并重新挂 MAX, 形成链式连跳(实测 134→133→132→131→130→129 连续
  //   整章重建+GC 黑闪 ~880ms/章, 用户感知"按翻页键一直重定向、像连续翻章节")。
  //   【语义】窗口期吞掉本次翻页(不跨章、不翻页), 刷新自动翻页计时防补枪;
  //   落地后哨兵已消费、currentPage=新章末页, 翻页回到正常章内行为, "章首按
  //   上一页跳上一章 / 章末按下一页跳下一章"的原有跨章能力完全保留。
  const bool jumpInFlight =
      chapterJumpPending_ ||
      (pendingPageJump.has_value() &&
       *pendingPageJump == std::numeric_limits<uint16_t>::max());
  if (jumpInFlight) {
    lastPageTurnTime = millis();
    return;
  }
  if (isForwardTurn) {
    // [2026-11-13 用户指令] 已在全书最后一页再按"下一页": 不再切到 End-of-book 屏,
    //   改弹 toast"已经是最后一页"(STR_ALREADY_LAST_PAGE)并停在原页。
    //   判定与下方切章分支完全同参: 章已完全铺完(!isBuilding && !isPartial) && 在章末页
    //   && 已是最后一章。pageCount==0 的空章不算"读完"(保留跳下一章的旧行为)。
    const bool atSectionEnd = section->currentPage >= static_cast<int>(section->pageCount) - 1;
    const bool sectionExhausted = section->pageCount > 0 && atSectionEnd && !section->isBuilding() && !section->isPartial();
    const bool atLastChapter = epub->getSpineItemsCount() > 0 && currentSpineIndex >= epub->getSpineItemsCount() - 1;
    if (sectionExhausted && atLastChapter) {
      automaticPageTurnActive = false;  // 自动翻页到此为止(否则每个间隔反复弹 toast)
      showLastPageMessage = true;
      lastPageMessageTime = millis();
      lastPageTurnTime = millis();
      requestUpdate();
      return;
    }
    // Advance within the section while there are (or may still be) more pages: either a built
    // page ahead, or the section is still building (windowed), in which case more pages exist
    // beyond the current watermark and render()'s ensure-built pump will lay them out. Only when
    // the section is fully built AND we're on its last page do we move to the next spine -- using
    // the live pageCount alone would mistake the build watermark for the end of a giant spine.
    // [2026-11-05 partial 末页误判修复] 反序列化 partial(扩展构建被 defer / 上次 OOM 挂起)时
    //   isBuilding()==false(Section.h:127 只看 build_ 是否存活), 旧条件把已铺页数水位当成章尾:
    //   在 partial 最后一页按"下一页"会错误切到下一 spine(真实章节还有未铺页) = "跳转不对"。
    //   partial_==true 蕴含水位之外必有未铺页(构建正常完成会清 partial_, Section.cpp:680/687),
    //   故与 isBuilding() 同等对待: currentPage++ 交由 render 的同步扩页泵(partial+越界 →
    //   INDEXING 弹窗 + 续铺)处理, 铺出下一页后正常显示。
    if (section->currentPage < section->pageCount - 1 || section->isBuilding() || section->isPartial()) {
      section->currentPage++;
    } else {
      // We don't want to delete the section mid-render, so grab the semaphore
      {
        RenderLock lock(*this);
        nextPageNumber = 0;
        currentSpineIndex++;
        section.reset();
      }
    }
  } else {
    if (section->currentPage > 0) {
      section->currentPage--;
    } else if (currentSpineIndex > 0) {
      // We don't want to delete the section mid-render, so grab the semaphore
      {
        RenderLock lock(*this);
        nextPageNumber = 0;
        pendingPageJump = std::numeric_limits<uint16_t>::max();
        currentSpineIndex--;
        section.reset();
      }
    }
  }
  lastPageTurnTime = millis();
  requestUpdate();
}

// TODO: Failure handling
void EpubReaderActivity::render(RenderLock&& lock) {
  if (!epub) {
    return;
  }

  const auto showPendingSyncSaveError = [this]() {
    if (!pendingSyncSaveError) return;
    pendingSyncSaveError = false;
    GUI.drawPopup(renderer, tr(STR_SAVE_PROGRESS_FAILED));
  };

  // A section build failure (e.g. an invalid/corrupt EPUB that fails XML parsing) leaves the
  // "Indexing" popup on screen with no way forward. Surface an explicit error instead of hanging.
  // clearScreen first so the error popup doesn't overlay the stale "Indexing" popup.
  // [2026-10-23 构建 OOM 根治·v2] oomAborted 由调用方在 section.reset() 前从
  //   Section::lastBuildOomAborted() 取证(abort 现场置位的铁证) —— 不能事后量
  //   ESP.getMaxAllocHeap(): abandonBuild 释放构建上下文后堆回弹, 事后测量会误判堆健康
  //   (实测 abort 时 largest=9716, 弹错误框时已回弹 >20KB, v1 的堆门控因此失效)。
  //   OOM 致败 → 静默重启回本书(重启后堆全新, 构建必然有头寸); 预算 RTC_NOINIT 连续
  //   计数(max 2), 构建铺出 ≥1 页即清零(2026-11-25 放宽, 见下方清零点), 防不可构建的书
  //   重启死循环; 预算耗尽再走原地深度释放+重试一次, 仍失败才弹窗; 真正的坏书/SD 错误
  //   (非 OOM)仍走普通错误弹窗。
  const auto showBuildError = [this](bool oomAborted, bool oomPartialSaved, bool oomAdvanced) {
    // [2026-10-28 大章节 OOM 根治] OOM 但已落盘 partial(section->isPartial()==true): 不静默重启、
    //   不弹错。render() 下一轮重新 loadSectionFile 命中 partial, 显示已铺的前 N 页; loop() 后台续建
    //   在堆允许时把章节往前铺。93KB 大章被切成多次续建, 峰值内存受限, 最终可读, 且彻底消灭
    //   "无限重启"死循环。仅当连 1 页都铺不出(无 partial)才走原重启/弹错兜底。
    if (oomAborted && oomPartialSaved) {
      // [2026-11-05 翻页卡屏修复] OOM 已落盘 partial: 续渲染重新 loadSectionFile 命中 partial 恢复可读。
      //   旧门控"仅 oomAdvanced 才 requestUpdate"在同步扩页失败(翻页跨水位 OOM, 无新页铺出)时会把屏幕
      //   冻在旧内容/索引弹窗上 —— 用户感知"翻页内容不变化"。现在同步扩页泵失败路径已把 nextPageNumber
      //   钳到 partial 覆盖范围(见下方三处钳制), 重载必走 "Partial covers target" defer 分支直接渲染
      //   已铺页并终止, 不会陷入"重建到同一水位又 OOM"的无限循环 —— 故无进展也续渲染。
      //   例外: 显式跳页/百分比跳转尚未消费时(target 在水位之外, 重载会重试构建), 保持旧门控防无限
      //   OOM 循环, 由用户下一次按键触发恢复。同步扩页泵到达此处时 pendingPageJump/pendingPercentJump
      //   均已在上方 if(!section) 块内消费(:1616/:1675), 正常翻页恒为 jumpPending=false。
      const bool jumpPending = pendingPageJump.has_value() || pendingPercentJump;
      if (oomAdvanced || !jumpPending) requestUpdate();  // 触发下一轮 render 重新 loadSectionFile 命中 partial 并续建
      return;
    }
    if (oomAborted && readerBuildRestartBudgetConsume()) {
      LOG_ERR("ERS", "Build aborted by OOM guard (fragmented heap) -> silent reboot to reader");
      // [2026-10-27 章节跳转修复] 重启前先把"本次想到达的位置"落盘到 progress.bin。
      //   章节跳转时 currentSpineIndex 已被改为目标章(如 7)、nextPageNumber=0, 但本次构建
      //   在铺出任何一页之前就被 OOM guard 中止(大章节首屏都还没渲染出来), 而每页自动保存
      //   发生在"成功渲染一页"之后 —— 所以此刻 progress.bin 仍停在跳转【前】的旧位置。若不
      //   先落盘就重启回阅读器, 重开后 loadProgress 会恢复到旧章, 跳转等于白做(用户实测: 选章
      //   黑屏重启回主页/旧章)。此刻 SD 已挂载(阅读器正用卡), saveProgress 写盘安全; 即便写盘
      //   失败也不阻塞重启(宁可回旧位置也别卡死)。pageCount 传 0: OOM 时总页数未铺完, 不写估计值,
      //   重开构建会重算。spine/page 用 nextPageNumber(导航目标)而非 section->currentPage(可能已被 reset 置空)。
      if (!saveProgress(currentSpineIndex, nextPageNumber, 0)) {
        LOG_ERR("ERS", "Pre-reboot progress save failed; reboot will resume at last persisted position");
      }
      GUI.drawPopup(renderer, tr(STR_JUMPING));
      delay(1200);            // 等 e-ink 物理刷新完成, 保证 toast 真实上屏
      // [2026-11-02] 重启前真·黑刷已集中到 silentRestartToReader() 内的 blackFlashBeforeRestart(), 此处删除避免双黑闪。

      silentRestartToReader();  // 软重启回本书(重启堆全新, 构建必然有头寸; 位置已落盘)
      return;
    }
    // [2026-11-25 v7.5 预算耗尽不躺平] OOM 且重启预算已耗尽: 不直接弹"索引失败", 先
    //   原地深度释放+重试一次。字形位图/advance 缓存是按需重载型(构建期排版用不上字形
    //   位图), 释放动作本身促成相邻空闲块合并, largest 立即回弹; requestUpdate 触发下一
    //   轮 render 重载/重建, 缓存已卸下大概率直接越过 OOM 闸门。不消耗重启预算、不重启。
    //   buildInPlaceRetryUsed_ 保证每个预算周期最多重试一次, 无原地死循环; 重试也失败才
    //   弹窗(并复位标志, 待下次铺出页恢复成功后再武装)。
    if (oomAborted) {
      if (!buildInPlaceRetryUsed_) {
        buildInPlaceRetryUsed_ = true;
        const uint32_t largestBefore = ESP.getMaxAllocHeap();
        renderer.releaseSdCardFontCaches();
        LOG_INF("ERS", "Restart budget exhausted: in-place deep release (largest %uB -> %uB), retrying build",
                static_cast<unsigned>(largestBefore), static_cast<unsigned>(ESP.getMaxAllocHeap()));
        delay(500);       // 让释放后的空闲块完成合并
        requestUpdate();  // 下一轮 render 重载/重建
        return;
      }
      buildInPlaceRetryUsed_ = false;  // 原地重试也失败: 复位, 待恢复成功后再武装
    }
    renderer.clearScreen();
    GUI.drawPopup(renderer, tr(STR_INDEX_FAILED));
    automaticPageTurnActive = false;
  };

  // edge case handling for sub-zero spine index
  if (currentSpineIndex < 0) {
    currentSpineIndex = 0;
  }
  // based bounds of book, show end of book screen
  if (currentSpineIndex > epub->getSpineItemsCount()) {
    currentSpineIndex = epub->getSpineItemsCount();
  }

  // Show end of book screen
  if (currentSpineIndex == epub->getSpineItemsCount()) {
    // Sole load site: runs on the render task (serialized by RenderLock); the main
    // task only reads the suggestions once the loaded flag is published
    endOfBookOptions.loadOnce(epub->getPath());
    renderer.clearScreen();
    endOfBookOptions.render(renderer, mappedInput);
    renderer.displayBuffer();
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  // Apply screen viewable areas and additional padding
  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  // [2026-11-23 用户指令·上下边距 +10] 正文上下边距各 +10, 对齐 TXT 阅读器的 kTextOuterMargin(10)
  //   (TxtReaderActivity::recomputeLayout 2026-10-28 已有)。下边距 +10 同时把状态栏页码上移 10px
  //   (BaseTheme::drawStatusBar 的 textY 随 orientedMarginBottom 计算), 页码离屏底间隙同步 +10。
  //   viewport 高度变化经 .bin 头部 viewportWidth/Height 校验自动失效重建, 无需 bump 版本。
  constexpr int kTextOuterMarginVertical = 10;
  // [2026-11-26 本书样式] 边距走生效值(本书覆盖激活 → 本书记录的页边距)。
  const uint8_t effMargin = SETTINGS.effScreenMargin();
  orientedMarginTop += effMargin + kTextOuterMarginVertical;
  // [2026-08-19 用户需求] 阅读页左右边距: 全局 screenMargin 基础上再各 +20
  orientedMarginLeft += effMargin + 20;
  orientedMarginRight += effMargin + 20;

  const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();

  // reserves space for automatic page turn indicator when no status bar or progress bar only
  if (automaticPageTurnActive &&
      (statusBarHeight == 0 || statusBarHeight == UITheme::getInstance().getProgressBarHeight())) {
    orientedMarginBottom +=
        std::max(effMargin,
                 static_cast<uint8_t>(statusBarHeight + UITheme::getInstance().getMetrics().statusBarVerticalMargin)) +
        kTextOuterMarginVertical;
  } else {
    orientedMarginBottom += std::max(effMargin, statusBarHeight) + kTextOuterMarginVertical;
  }

  const uint16_t viewportWidth = renderer.getScreenWidth() - orientedMarginLeft - orientedMarginRight;
  const uint16_t viewportHeight = renderer.getScreenHeight() - orientedMarginTop - orientedMarginBottom;
  // Capture for loop()'s lazy partial-extension start (must match this render's layout params).
  buildViewportWidth = viewportWidth;
  buildViewportHeight = viewportHeight;

  const ReaderRenderSpec renderSpec = SETTINGS.readerRenderSpec(viewportWidth, viewportHeight);

  if (!section) {
    const auto filepath = epub->getSpineItem(currentSpineIndex).href;
    LOG_DBG("ERS", "Loading file: %s, index: %d", filepath.c_str(), currentSpineIndex);
    // [2026-11-25 v5.1 取证] 打出本次章节构建的实际排版参数(行距系数/字号/视口):
    //   "调行距没变化"争议时与落盘值对拍 —— 系数应等于行距倍数档(lineCompressionForLevel,
    //   1.0/1.1/1.2/1.3/1.45/1.6/1.75); 若系数正确而画面无变化才是渲染层问题。
    //   [2026-11-26 本书样式/词间距移除] 打的是【生效值】(本书覆盖优先), 词间距项已删。
    LOG_INF("ERS", "Section spec: font=%d lineCompression=%.3f viewport=%ux%u (lineSpacing=%u lsPx=%u indent=%u)",
            renderSpec.fontId, static_cast<double>(renderSpec.lineCompression), viewportWidth, viewportHeight,
            SETTINGS.effLineSpacingPct(), SETTINGS.effLetterSpacingPx(), SETTINGS.effParaIndentChars());
    section = std::unique_ptr<Section>(new Section(epub, currentSpineIndex, renderer));
    // Fresh section, fresh chance: a failed lazy extension start in a previous
    // section must not suppress watermark-triggered rebuilds for this one.
    partialRebuildStartFailed = false;

    // A finalized cache serves every page as-is. A partial cache (suspended build from a
    // previous session) serves its pages instantly too, but a build must still run to lay
    // out the rest -- it re-parses from the top in the background (HTML already cached,
    // pages are deterministic) and finalizes, so the partial machinery retires itself.
    const bool cacheLoaded = section->loadSectionFile(renderSpec);
    if (cacheLoaded) {
      // Matching render params means identical pagination, so the saved page number is valid
      // as-is: consume any pending settings-change reposition. Without this, a chapter total
      // saved while the section was still building (i.e. a watermark, not the real count)
      // would remap the resume page against the finalized count and teleport the reader.
      cachedChapterTotalPageCount = 0;
      // [2026-11-25 v5.1] 缓存命中 = spec 未变(如只改了暂不进 spec 的项), 无需重建 →
      //   消费掉 settingsRelayoutRebuild_, 防止残留标志让下次无关重建多弹提示。
      settingsRelayoutRebuild_ = false;
    }
    const bool cacheComplete = cacheLoaded && !section->isPartial();
    bool builtThisRender = false;  // [2026-10-27 选章修复] 本次 render 是否跑了前台构建(选章后静默重启判定用)
    if (!cacheComplete) {
      if (section->isPartial()) {
        LOG_DBG("ERS", "Partial cache found (%d pages), resuming build...", section->pageCount);
      } else {
        LOG_DBG("ERS", "Cache not found, building...");
      }

      // Jumps that need the final pagination or the anchor map -- explicit page jumps,
      // fragment anchors, percent jumps, and cross-setting progress repositioning -- can't
      // resolve their landing page until the whole chapter is laid out, so they take the full
      // (blocking) build with the indexing popup. Everything else -- plain forward reads, resume,
      // and explicit page jumps -- only needs a specific page, so it builds incrementally to that
      // page and finishes the rest in loop(). The settings-change reposition (cachedChapterTotal*)
      // is NOT a full-build trigger: it's deferred to applyDeferredReposition() once the real page
      // count is known, so it never blocks the first page.
      // Only a percent jump truly needs the whole chapter up front (percent -> page needs the final
      // page count). Anchor jumps (TOC / chapter select / footnotes) resolve incrementally below --
      // the anchor is recorded as its page is laid out, so a chapter-top anchor lands on page 0
      // without indexing the whole chapter.
      const bool needsFullBuild = pendingPercentJump;
      if (needsFullBuild) {
        // [2026-11-11 用户指令] 恢复 Indexing 提示(2026-11-07 曾去掉): 全量构建前先推屏一次,
        //   e-ink 持久显示, 用户能看到"正在索引"而非冻屏。
        const std::string indexingSub = GUI.indexingSubtitle(epub ? static_cast<size_t>(epub->getBookSize()) : 0);
        GUI.drawPopup(renderer, tr(STR_INDEXING), /*refresh=*/true, indexingSub.c_str());
        // [2026-11-16 用户指令·黑刷废除] 原 pagesUntilFullRefresh=1 + forceFullClearNext()(构建后
        //   首绘 GC 清 ghost)已删除 —— 黑基模式每帧独立驱动(见本文件 showBuildPopup 同款注释),
        //   弹窗→正文翻转换帧即擦除, 无 ghost 前提; 重饱和归全局 12 次黑刷。
        // [2026-11-11 用户指令] 恢复构建中重绘: 帧缓冲借给构建器期间(hasFrameBuffer()==false)
        //   沿用已推屏的持久画面, 可用时重绘弹窗(解析器 image probe 前回调)。
        const auto popupFn = [this]() {
          if (renderer.hasFrameBuffer()) {
            const std::string indexingSub = GUI.indexingSubtitle(epub ? static_cast<size_t>(epub->getBookSize()) : 0);
            GUI.drawPopup(renderer, tr(STR_INDEXING), /*refresh=*/true, indexingSub.c_str());
          }
        };
        // Lend the framebuffer's 48 KB to the blocking full build; restored
        // (white) at scope exit, and the page render below redraws everything.
        // [2026-10-27 用户指令] 构建期同时释放 _prevFb 52KB(见 PrevFbReleaseScope 注释)。
        //   整书重建(重建索引/设置变更)必然重, 无条件释放; ensure 失败时置位
        //   prevFbRestorePending_ 交 loop() 重试。
        PrevFbReleaseScope prevFbScope(&prevFbRestorePending_);
        GfxRenderer::FrameBufferLoan loan(renderer);
        if (!section->createSectionFile(renderSpec, popupFn)) {
          LOG_ERR("ERS", "Failed to persist page data to SD");
          const bool oomAborted = section->lastBuildOomAborted();  // reset 前取证(见 showBuildError)
          const bool oomPartial = section->isPartial();            // [2026-10-28] OOM 已落盘 partial?
              const bool oomAdvanced = section->lastSuspendAdvanced();
          section.reset();
          loan.end();  // restore before anything draws
          showBuildError(oomAborted, oomPartial, oomAdvanced);
          return;
        }
        loan.end();
      } else {
        // [2026-11-25 v5.1] 设置变更重建: 无条件续接"正在索引"弹窗(handler Back 时已推屏一次
        //   toast, 此处 build 前再画一帧保证构建期间持久可见), 消费后清标志。
        const bool forceRebuildPopup = settingsRelayoutRebuild_;
        settingsRelayoutRebuild_ = false;
        // Lay out just enough to show the landing page; loop() builds the rest behind it. Show the
        // indexing popup up front only when the build will actually be slow: a large spine (its
        // whole HTML must be inflated before page 1 can lay out -- the giant single-spine case), or
        // a deep resume/jump that must lay out many pages to reach the landing page. Tiny sections
        // build in a blink and stay popup-free.
        const int target = pendingPageJump.has_value() ? *pendingPageJump : (nextPageNumber < 0 ? 0 : nextPageNumber);
        const bool anchorJump = !pendingAnchor.empty();

        // Landing well inside a partial: the page (or anchor, via the on-disk map) is already
        // servable, so don't restart the extension build now -- it re-lays out the WHOLE chapter
        // from page 0 (minutes of background CPU + SD writes on a giant spine), pure waste when
        // the reader never nears the watermark this session. loop() starts it lazily once the
        // reader is within PARTIAL_REBUILD_START_MARGIN pages of the watermark.
        if (section->isPartial() &&
            (anchorJump ? section->getPageForAnchor(pendingAnchor).has_value()
                        : target + PARTIAL_REBUILD_START_MARGIN < static_cast<int>(section->pageCount))) {
            LOG_DBG("ERS", "Partial covers target %d of %d; deferring extension build", target, section->pageCount);
          } else {
            builtThisRender = true;  // [2026-10-27 选章修复] 进入前台构建块(选章后静默重启判定用)
          const size_t spineBytes =
              epub->getCumulativeSpineItemSize(currentSpineIndex) -
              (currentSpineIndex > 0 ? epub->getCumulativeSpineItemSize(currentSpineIndex - 1) : 0);
          // Popup only when the build will actually be slow: a big spine whose HTML still needs
          // inflating (the multi-second cost), or a deep page target. A reopen with cached HTML builds
          // fast, so no popup -- that's what made an already-indexed book look like it was reindexing.
          // A partial cache that already covers the target page shows it instantly: never popup.
          const bool willInflate = !section->hasHtmlCache();
          bool showPopup;
          // [2026-11-25 v5.1] 弹窗文案默认"正在跳转"(JUMPING, 本分支均由用户主动跳转/切章触发);
          //   设置变更重建强制改"正在索引"(INDEXING), 与用户语义一致。
          StrId popupId = StrId::STR_JUMPING;
          if (anchorJump) {
            // An anchor jump's cost is bounded by the anchor's page, not `target`. An anchor already
            // in the on-disk map (partial or finalized cache) lands instantly: no popup. Otherwise it
            // lies beyond the indexed watermark and the build may lay out the whole spine to find it,
            // so gate on spine size alone -- laying out a big spine takes seconds even with cached
            // HTML. Ordinary chapter-top TOC jumps resolve on page 0 and stay popup-free.
            // [2026-11-12 用户指令"跳转要等时要显示正在跳转"] 补 willInflate 条件: 未缓存章节
            //   (需从 SD 解析 HTML, 中小章节也要 1-3s)此前因 spineBytes 不过大章节阈值而无提示干等。
            showPopup = !section->findAnchor(pendingAnchor).has_value() &&
                        (willInflate || spineBytes > BUILD_POPUP_BYTE_THRESHOLD);
          } else {
            const bool targetAvailable = target < static_cast<int>(section->pageCount);
            // [2026-11-12 用户指令"切换下一章有时要等一会, 要显示正在跳转"] 门槛放宽: 原
            //   "(大章节 且 需解析 HTML) 或 深页目标" 漏掉中等章节首次进入(需 inflate 但
            //   spineBytes 未过阈值) → 数秒零反馈干等。现只要"目标页不能立即落位 且 需解析
            //   HTML"即提示; 已缓存章节重入(hasHtmlCache)仍瞬时无弹窗。
            //   [2026-11-25 v5.1] 设置变更重建强制提示(forceRebuildPopup, 文案 INDEXING):
            //   用户明确要求"返回弹吐司, 索引完回阅读页"。
            showPopup = forceRebuildPopup ||
                        (!targetAvailable && (willInflate || target > BUILD_POPUP_PAGE_THRESHOLD));
            if (forceRebuildPopup) popupId = StrId::STR_INDEXING;
          }
          if (showPopup) {
            // [2026-11-12 用户指令] 文案 INDEXING → JUMPING("正在跳转"): 本分支均由用户主动
            //   跳转/切章触发, 语义是"跳转中"; onEnter 恢复进度的阻塞构建(showBuildPopup)
            //   仍显示 INDEXING, 语义不变。[2026-11-25 v5.1] 设置变更重建经 popupId 强制 INDEXING。
            //   注意 tr() 是宏(StrId::id 拼接), 变量下标必须走 I18N.get()。
            GUI.drawPopup(renderer, I18N.get(popupId), /*refresh=*/true);
            // [2026-11-16 用户指令·黑刷废除] 原 pagesUntilFullRefresh=1(弹窗 ghost 清理)已删除
            //   —— 黑基模式每帧独立驱动, 弹窗→正文换帧即擦除(同 showBuildPopup 注释)。
          }
          // [2026-11-16 用户指令·黑刷废除] 原 forceFullClearNext()(构建后首绘 GC 黑闪)已删除,
          //   重饱和归全局 12 次黑刷(main.cpp onPreRender)。
          // Mid-build popup surfacing for slow builds the predictive gates can't
          // see (image extraction/probing inside a single page, or any chunk
          // overrunning the deadline). The parser fires the callback before the
          // first image probe; buildPopupPending gates it to this blocking phase
          // so a background build in loop() can never draw over a displayed page.
          buildPopupPending = !showPopup;
          const unsigned long buildStartMs = millis();
          bool started;
          // [2026-10-23 二次修复·切第五章 OOM] 借出范围从 startBuild 扩大到整个前台构建(含下方
          //   buildSomeMore chunk 循环): 实测即便 _prevFb 已释放, 构建分页状态逐页累积 + 堆碎片化,
          //   largest 仍跌到 12.2KB < 16KB guard(此时 free 还有 68KB —— 纯碎片化问题, 2026-10-23
          //   切第五章 log 两次构建同点失败)。48KB 主帧缓冲是当时最大的连续块, 全程借出后
          //   largest ≈ 60KB, 构建可完成。代价: 构建期间索引弹窗静默(hasFrameBuffer()==false,
          //   deadline 检查空转, 构建结束统一清 buildPopupPending); end() 后帧缓冲全白重建,
          //   下方页面渲染本来就从零重画, 无影响。失败路径必须先 buildLoan.end() 再
          //   showBuildError()(弹窗绘制需要帧缓冲)。内层 loan 在外层激活时为 inert(嵌套保护)。
          //   [2026-10-27 用户指令] 构建期同时释放 _prevFb 52KB(见 PrevFbReleaseScope 注释)。
          //   [2026-10-27 切页慢修复·门控] 只在预测为重构建(showPopup==true, 弹窗已推屏)时
          //     才释放 _prevFb。轻量部分续建(无弹窗, 前台仅 startBuild)原本也跟着释放,
          //     而后台 loop() 续建会把腾出的 52KB 连续块啃碎 → scope 析构 ensure 失败 →
          //     _prevFb 永久丢失 → 之后每页 baseless 全刷(白闪 ~600ms) = "切页很慢"的
          //     主因(log :9303/:18873/:30816 ensurePrevFrameBuffer failed)。轻构建不需要
          //     这 52KB(实测 startBuild+首 chunk 在未释放时也能过 16KB guard)。
          // [2026-11-07 用户指令: 不用的先释放, 要用到的再申请] 构建前若堆最大连续块低于阈值,
          //   先释放 SD 字形位图/advance 缓存再构建 —— 注意这不是 _prevFb(差分基准, 按用户指令
          //   绝不释放), 而是按需重载型缓存: 构建期排版用不上字形位图, 释放后 largest 立即回弹
          //   (实测可回 ~14KB), 下一次渲染自动从 SD 逐字重载(releaseSdCardFontCaches 语义, 无需
          //   手动重建)。目的: 打破 d11 spine1 实测的 "largest<16KB → OOM guard abort → 挂起 1 页
          //   → 恢复构建(largest 仅 7.4KB) → 再撞 guard" 的反复挂起循环。
          // [2026-11-11 阈值 24KB→48KB·用户指令"不用的缓存要清掉"] 原阈值(16K+8K=24KB)在霍乱
          //   实测场景全部漏触发: partial 重放构建时 largest=30.9/31.9/37.9KB(MEM log 四次实证),
          //   全高于 24KB → 字形缓存不释放 → 重放期间字形缓存块+逐页排版分配把堆切碎 → 解析器
          //   堆预算分配被拒(graceful OOM, Section.cpp:459) → 水位永不前进 → 每次按键重放全章。
          //   48KB 覆盖上述全部失败现场; 释放后 largest 回弹 ~14KB, 重放分配模式更干净。
          //   页面本身已是逐页落盘即释放(onPageComplete, Section.cpp:75), 无"页面累积"可清。
          static constexpr size_t kBuildFontCacheReleaseFloor = 48u * 1024u;
          const uint32_t largestBeforeBuild = ESP.getMaxAllocHeap();
          if (largestBeforeBuild < kBuildFontCacheReleaseFloor) {
            renderer.releaseSdCardFontCaches();
            LOG_INF("ERS", "Released SD font caches before build (largest %uB < 48KB floor)",
                    static_cast<unsigned>(largestBeforeBuild));
          }
          std::optional<PrevFbReleaseScope> prevFbScope;
          // [2026-10-27 选章修复] 选章跳转(chapterJumpPending_)无条件释放 _prevFb 52KB:
          //   选章走 anchor jump 增量构建分支, 原仅 showPopup(大章节)才释放, 中小章节
          //   (spineBytes<=BUILD_POPUP_BYTE_THRESHOLD)/锚点已在 partial 命中时 showPopup=false →
          //   _prevFb 仍占 52KB → advance table 分配失败 → OOM guard → silent reboot 循环
          //   (#1/2, #2/2 后回主页/旧章, 见用户 log)。选章是用户主动重操作, 必须保证构建有头寸。
          // [2026-11-07 撤回] 今日曾两度扩大释放范围(首渲前释放→前台构建一律让出), 均按用户
          //   指令撤销: 文本类 EPUB 的 _prevFb 不经用户明确说明一律不释放, 本处恢复为
          //   2026-10-27 的原门控(showPopup || chapterJumpPending_)。
          const bool releasePrevFb = showPopup || chapterJumpPending_;
          if (releasePrevFb) prevFbScope.emplace(&prevFbRestorePending_);
          // [2026-11-11 构建可取消] 前台构建进行中标志: loop() 任务据此拦截 Back 键置取消标志,
          //   下方 chunk 循环在边界消费。进入前清残留(正常路径出口已复位, 双保险)。
          foregroundBuildActive_ = true;
          buildCancelRequested_ = false;
          GfxRenderer::FrameBufferLoan buildLoan(renderer);
          {
            // Lend the framebuffer's 48 KB to startBuild only (the spine HTML
            // inflation peak). The chunk loop below runs without it so the popup
            // can draw mid-build; background chunks never had the loan either.
            GfxRenderer::FrameBufferLoan loan(renderer);
            started = section->startBuild(renderSpec, [this] { showBuildPopup(); });
          }
          if (!started) {
            LOG_ERR("ERS", "Failed to start section build");
            const bool oomAborted = section->lastBuildOomAborted();  // reset 前取证(见 showBuildError)
            const bool oomPartial = section->isPartial();            // [2026-10-28] OOM 已落盘 partial?
              const bool oomAdvanced = section->lastSuspendAdvanced();
            section.reset();
            buildPopupPending = false;
            buildLoan.end();
            foregroundBuildActive_ = false;  // [2026-11-11] 出口复位
            showBuildError(oomAborted, oomPartial, oomAdvanced);
            return;
          }
          while (!section->isBuildComplete() &&
                 (anchorJump ? !section->findAnchor(pendingAnchor) : static_cast<int>(section->pageCount) <= target)) {
            // Anchor jump: build until the anchor's page is laid out (usually page 0), checking a
            // partial's on-disk anchor map too so an already-indexed anchor resolves immediately.
            // Otherwise: build until the target page exists. loop() builds the rest behind it.
            // [2026-11-11 Back 取消] chunk 边界检查取消标志(loop 任务在构建期间持续运行, Back 置位)。
            //   取消 = suspendBuild() 把已铺页落盘 partial(不丢) + 还原到跳转前最后成功显示的位置。
            //   取消延迟 = 一个 chunk(BUILD_PAGES_PER_CHUNK 页, 亚秒级)。
            if (buildCancelRequested_) {
              LOG_INF("ERS", "Build cancelled by Back (spine %d, %d pages built) -> restore to spine %d p%d",
                      currentSpineIndex, static_cast<int>(section->pageCount),
                      cancelRestoreSpine_, cancelRestorePage_);
              // 作用: Section::suspendBuild() —— 停止解析上下文并把已铺页以 partial 版本落盘
              //   (与 OOM 挂起同路径), 已铺页下次秒开, 水位保留。
              section->suspendBuild();
              section.reset();
              buildPopupPending = false;
              buildLoan.end();
              foregroundBuildActive_ = false;
              buildCancelRequested_ = false;
              if (cancelRestoreSpine_ >= 0) {
                // 还原到跳转前最后成功显示的位置(每次页面渲染成功后记录)。
                currentSpineIndex = cancelRestoreSpine_;
                nextPageNumber = cancelRestorePage_;
              } else {
                // 本会话尚无成功渲染(开书首帧即在构建): 兜底渲染目标章第 0 页(partial 覆盖即秒开)。
                nextPageNumber = 0;
              }
              pendingPageJump.reset();   // 撤销未消费的跳转(否则下一帧 render 会重新构建)
              pendingPercentJump = false;
              pendingAnchor.clear();
              requestUpdate();           // 下一轮 render 重载(还原章/目标章)并显示
              return;
            }
            if (buildPopupPending && millis() - buildStartMs >= BUILD_POPUP_DEADLINE_MS) {
              // The predictive gates guessed fast but the build blew the silent budget.
              showBuildPopup();
            }
            if (!section->buildSomeMore(BUILD_PAGES_PER_CHUNK)) {
              LOG_ERR("ERS", "Failed during incremental section build");
              const bool oomAborted = section->lastBuildOomAborted();  // reset 前取证(见 showBuildError)
              const bool oomPartial = section->isPartial();            // [2026-10-28] OOM 已落盘 partial?
              const bool oomAdvanced = section->lastSuspendAdvanced();
              section.reset();
              buildPopupPending = false;
              buildLoan.end();
              foregroundBuildActive_ = false;  // [2026-11-11] 出口复位
              showBuildError(oomAborted, oomPartial, oomAdvanced);
              return;
            }
          }
          buildLoan.end();
          buildPopupPending = false;
          foregroundBuildActive_ = false;  // [2026-11-11] 正常完成出口复位
        }
      }
    } else {
      LOG_DBG("ERS", "Cache found, skipping build...");
    }

    if (pendingPageJump.has_value()) {
      section->currentPage = *pendingPageJump;
      pendingPageJump.reset();
    } else {
      section->currentPage = nextPageNumber;
      if (section->currentPage < 0) {
        section->currentPage = 0;
      }
    }

    if (!pendingAnchor.empty()) {
      // Resolve from the pages laid out so far and/or the on-disk map (finalized or partial).
      const auto page = section->findAnchor(pendingAnchor);
      if (page) {
        section->currentPage = *page;
        LOG_DBG("ERS", "Resolved anchor '%s' to page %d", pendingAnchor.c_str(), *page);
      } else {
        LOG_DBG("ERS", "Anchor '%s' not found in section %d", pendingAnchor.c_str(), currentSpineIndex);
      }
      pendingAnchor.clear();
    }

    // [2026-10-27 选章修复] 选章跳转构建完成后静默重启回本书该页(用户指令: "索引完成之后就重新。
    //   重新静默，重启，打开图书那一页")。
    //   背景: 选章时上面已为构建腾出连续堆而释放 _prevFb(52KB 差分基准)。若不重启, 后台
    //   loop() 续建会把腾出的 52KB 连续块啃碎 → _prevFb 永久丢失 → 之后每页 baseless 全刷
    //   (白闪 ~600ms)="切页慢"主因(2026-10-27 回归笔记)。重启后堆全新, 首帧整页重画无残影,
    //   _prevFb 被正常重建 → 回到差分快刷。
    //   仅"本次 render 真为选章跑了前台构建(builtThisRender)"才重启; 章节已缓存/partial 命中
    //   目标页(未走构建块)不重启(本就没占 _prevFb, 无需恢复)。
    //   silentRestartToReader() 内部 ESP.restart() 不返回, 下方 return 仅为静态分析兜底。
    if (chapterJumpPending_) {
      chapterJumpPending_ = false;
      if (builtThisRender) {
        // [2026-10-31 F2] baseless 整会话模式下 _prevFb 恒为 null(开书即释放, 永不重建), 选章构建
        //   后没有"丢失 52KB 差分基准"可恢复 —— 原 silent restart 的唯一目的(重启后重建 _prevFb →
        //   回差分快刷)在 baseless 下完全失效(重启后 onEnter 又会 setBaselessMode(true) 立刻再释放)。
        //   故 baseless 下跳过整机重启: 省去"黑闪(memset 0x00+FULL_REFRESH) + 面板复位黑 + 开机
        //   600ms 白闪"的又黑又闪, 直接在本实例继续渲染选章目标页(仍是 baseless 白刷, 但那是每页
        //   常态而非重启级打断)。仍落盘选章目标进度, 保证休眠/断电后能正确续读到本章该页。
        //   非 baseless(其它板型/未来路径)仍走原重启逻辑不变。
        saveProgress(currentSpineIndex, section ? section->currentPage : 0,
                     section ? section->estimatedTotalPages() : 0);
        if (!display.isBaselessMode()) {
          LOG_INF("ERS", "Chapter jump build done -> silent restart to reader (spine %d, page %d)",
                  currentSpineIndex, section ? section->currentPage : 0);
          GUI.drawPopup(renderer, tr(STR_JUMPING));
          delay(1200);               // 等 e-ink 物理刷新完成, 保证 toast 真实上屏
          // [2026-11-02] 重启前真·黑刷已集中到 silentRestartToReader() 内的 blackFlashBeforeRestart(), 此处删除避免双黑闪。

          silentRestartToReader();   // 软重启回本书(堆全新, _prevFb 重建); ESP.restart() 不返回
          return;                    // 兜底(静态分析/工具需要显式退出点)
        } else {
          LOG_INF("ERS", "Chapter jump (baseless): skip restart, continue at spine %d page %d",
                  currentSpineIndex, section ? section->currentPage : 0);
        }
      }
    }

    if (pendingPercentJump && section->pageCount > 0) {
      // Apply the pending percent jump now that we know the new section's page count.
      int newPage = static_cast<int>(pendingSpineProgress * static_cast<float>(section->pageCount));
      if (newPage >= section->pageCount) {
        newPage = section->pageCount - 1;
      }
      section->currentPage = newPage;
      pendingPercentJump = false;
    }
  }

  // [2026-10-23] 清零"构建 OOM 重启"预算(连续失败计数, 见 SilentRestart.h / main.cpp)。
  //   [2026-11-25 v7.5 条件放宽: isBuildComplete → pageCount>0] 原条件过苛 —— 增量构建
  //   几乎总以 suspend 收尾("Suspended build: N pages persisted"不算完整完成), 计数一旦
  //   消耗整天不清零, 用户实测: 一天调几次行距/布局, 两次重启额度烧光后弹"索引失败"。
  //   安全性: 扣预算只发生在"零页 abort"(能铺出页的 OOM 走 partial 续建那条路, 不扣
  //   预算), 所以"铺出 ≥1 页"就等于"这次恢复了", 清零不可能复活无限重启循环 —— 不可
  //   构建的书依旧连续两次零页 abort 烧光额度后弹错, 与原设计等价。同时复位原地重试
  //   标志(见 showBuildError): 恢复成功后允许下次预算耗尽再深度重试一次。
  if (section && section->pageCount > 0) {
    readerBuildRestartBudgetReset();
    buildInPlaceRetryUsed_ = false;
  }

  // Extend the build to the requested page if needed (for partials and in-progress builds).
  // This runs every render, so it covers both the first page and any forward turn that gets
  // ahead of the background builder; pages already built do no work here.
  //
  // Crossing a partial's watermark before the extension rebuild has caught up means a
  // synchronous wait spanning the remaining prefix re-layout -- potentially tens of
  // seconds on a giant spine. [2026-11-07 用户指令] 去掉 "Indexing" 提示: 此处不再推屏
  // STR_INDEXING 弹窗(白卡片抢屏), 同步扩页期间画面保持构建前那一帧(面板持久显示)。
  // [2026-11-16 用户指令·黑刷废除] 原 pagesUntilFullRefresh=1(扩页后首绘全清)+ :1948 的
  //   forceFullClearNext 已删除 —— 黑基模式每帧独立驱动, 构建后首绘以常量黑为基准无 ghost;
  //   重饱和归全局 12 次黑刷(main.cpp onPreRender)。
  if (section->isPartial() && section->currentPage >= static_cast<int>(section->pageCount)) {
    LOG_DBG("ERS", "Partial watermark crossing: sync extend build (Indexing popup suppressed)");
  }
  // [2026-10-23 三修·上一页 OOM] 同步扩页构建(翻页跨过 partial 水位线 / 翻页快过后台 builder)是
  //   第三个 buildSomeMore 调用点, 与切章构建一样会被 16KB OOM guard 拒绝 —— 用户实测: 选第五
  //   章落地成功, 按上一页即"解析索引失败"(此时 _prevFb 已释放, free 68KB 但碎片化, largest
  //   12.2KB)。与切章构建同款处置: 全程借出 48KB 主帧缓冲 + 预约白刷(注: 原"释放 _prevFb"
  //   回收逻辑已按用户指令撤回, 构建期不动差分基准, OOM 由 showBuildError 取证+重启兜底)。
  //   精确门控: 仅当本轮 render 真的会同步构建时才借出, 否则普通翻页保持 DU 无闪。
  //   loan 结束后帧缓冲全白重建, 下方 clearScreen+整页重画本来就会发生; 失败路径先 end() 再
  //   showBuildError()(弹窗绘制需要帧缓冲)。弹窗在上方的 drawPopup 已刷屏, 不受借出影响。
  //   两个循环的进入条件都被 syncExtendBuild 蕴含(partial+越界 → 循环A; building+越界 → 循环B),
  //   故可整体放进同一个门控作用域, 借出只在真构建时发生。
  if ((section->isPartial() || section->isBuilding()) &&
      section->currentPage >= static_cast<int>(section->pageCount)) {
    // [2026-11-16 用户指令·黑刷废除] 原 forceFullClearNext()(构建后首绘全清)已删除 —— 黑基模式
    //   每帧独立驱动, 构建后首绘以常量黑为基准无 ghost; 重饱和归全局 12 次黑刷。
    // 作用: ESP.getMaxAllocHeap() → 同步扩页"借出 48KB 帧缓冲前"的堆最大连续块基线。与借出后
    //   的 [MEM] 周期打印对账, 量化 FrameBufferLoan 让出 48KB 对 largest 的冲击(2026-11-20 霍乱
    //   实测: 同步扩页期间 largest 一度 13.9KB, 贴 16KB 闸门)。
    LOG_INF("ERS", "Sync extend: page=%d watermark=%d, largest before fb-loan=%uB", section->currentPage,
            section->pageCount, static_cast<unsigned>(ESP.getMaxAllocHeap()));
    GfxRenderer::FrameBufferLoan extLoan(renderer);  // 48KB 主帧缓冲全程让给构建器
    while (section->isPartial() && section->currentPage >= static_cast<int>(section->pageCount)) {
      // Start a build to extend a partial toward the requested page.
      if (!section->isBuilding() && !section->startBuild(renderSpec)) {
        LOG_ERR("ERS", "Failed to start partial extension build");
        const bool oomAborted = section->lastBuildOomAborted();  // reset 前取证(见 showBuildError)
        const bool oomPartial = section->isPartial();            // [2026-10-28] OOM 已落盘 partial?
              const bool oomAdvanced = section->lastSuspendAdvanced();
        // [2026-11-05 回章首修复] 同上: 丢 section 前把位置钳到最后一个已铺页, 防重载回章首。
        if (section->pageCount > 0) {
          nextPageNumber = std::min(section->currentPage, static_cast<int>(section->pageCount) - 1);
          if (nextPageNumber < 0) {
            nextPageNumber = 0;
          }
        }
        section.reset();
        extLoan.end();
        showBuildError(oomAborted, oomPartial, oomAdvanced);
        return;
      }
      // Extend until either the target page exists or the build completes.
      while (!section->isBuildComplete() && section->currentPage >= static_cast<int>(section->pageCount)) {
        if (!section->buildSomeMore(BUILD_PAGES_PER_CHUNK)) {
          LOG_ERR("ERS", "Failed during incremental section build");
          const bool oomAborted = section->lastBuildOomAborted();  // reset 前取证(见 showBuildError)
          const bool oomPartial = section->isPartial();            // [2026-10-28] OOM 已落盘 partial?
              const bool oomAdvanced = section->lastSuspendAdvanced();
          // [2026-11-05 回章首修复] section.reset() 会丢掉真实阅读位置 currentPage(章内翻页只改
          //   currentPage, nextPageNumber 还停在进章时的值), 下一轮 render 重载 partial 后 :1620
          //   用过期的 nextPageNumber → 回到章节首页且把 progress 覆写成 page 0(2026-11-04 实机 log:
          //   读到 spine=1 page=16, OOM 中止后 Progress saved: spine=1 page=0)。
          //   钳到最后一个已铺页: 重载即命中 "Partial covers target" defer 分支秒出页,
          //   也不在水位之外重试构建造成 OOM 循环; loop() 后台续建照常把章节往前铺。
          if (section->pageCount > 0) {
            nextPageNumber = std::min(section->currentPage, static_cast<int>(section->pageCount) - 1);
            if (nextPageNumber < 0) {
              nextPageNumber = 0;
            }
          }
          section.reset();
          extLoan.end();
          showBuildError(oomAborted, oomPartial, oomAdvanced);
          return;
        }
      }
    }
    // For an in-progress incremental build, make sure the page we're about to show has been laid out.
    if (section->isBuilding()) {
      while (!section->isBuildComplete() && section->currentPage >= static_cast<int>(section->pageCount)) {
        if (!section->buildSomeMore(BUILD_PAGES_PER_CHUNK)) {
          LOG_ERR("ERS", "Failed during incremental section build");
          const bool oomAborted = section->lastBuildOomAborted();  // reset 前取证(见 showBuildError)
          const bool oomPartial = section->isPartial();            // [2026-10-28] OOM 已落盘 partial?
              const bool oomAdvanced = section->lastSuspendAdvanced();
          // [2026-11-05 回章首修复] section.reset() 会丢掉真实阅读位置 currentPage(章内翻页只改
          //   currentPage, nextPageNumber 还停在进章时的值), 下一轮 render 重载 partial 后 :1620
          //   用过期的 nextPageNumber → 回到章节首页且把 progress 覆写成 page 0(2026-11-04 实机 log:
          //   读到 spine=1 page=16, OOM 中止后 Progress saved: spine=1 page=0)。
          //   钳到最后一个已铺页: 重载即命中 "Partial covers target" defer 分支秒出页,
          //   也不在水位之外重试构建造成 OOM 循环; loop() 后台续建照常把章节往前铺。
          if (section->pageCount > 0) {
            nextPageNumber = std::min(section->currentPage, static_cast<int>(section->pageCount) - 1);
            if (nextPageNumber < 0) {
              nextPageNumber = 0;
            }
          }
          section.reset();
          extLoan.end();
          showBuildError(oomAborted, oomPartial, oomAdvanced);
          return;
        }
      }
    }
    extLoan.end();
  }

  // The requested page is now as built as it will get. If it still lands past the end,
  // clamp to the last real page: the UINT16_MAX "last page" sentinel from backward chapter
  // navigation, an explicit jump beyond a finished chapter, or a stale saved position.
  // Guarded on !isBuilding() because a still-building section's pageCount is only the current
  // watermark (not the final count) and has already been driven far enough by the loops above.
  if (!section->isBuilding() && section->pageCount > 0 &&
      section->currentPage >= static_cast<int>(section->pageCount)) {
    section->currentPage = section->pageCount - 1;
  }

  // Apply a deferred settings-change reposition now that the real page count is known (a no-op for
  // a plain resume / unchanged pagination). If still building, this defers to loop() on completion.
  applyDeferredReposition();

  renderer.clearScreen();

  if (section->pageCount == 0) {
    LOG_DBG("ERS", "No pages to render");
    renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_EMPTY_CHAPTER), true, EpdFontFamily::BOLD);
    renderStatusBar();
    renderer.displayBuffer();
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  if (section->currentPage < 0 || section->currentPage >= section->pageCount) {
    LOG_DBG("ERS", "Page out of bounds: %d (max %d)", section->currentPage, section->pageCount);
    renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_OUT_OF_BOUNDS), true, EpdFontFamily::BOLD);
    renderStatusBar();
    renderer.displayBuffer();
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  updateBookmarkFlag();

  {
    // Unified page read: the in-progress build's in-RAM table if it has reached the page,
    // otherwise the on-disk file (finalized section, or a partial from a previous session).
    auto p = section->loadPage(section->currentPage);
    if (!p) {
      LOG_ERR("ERS", "Failed to load page from SD - clearing section cache");
      automaticPageTurnActive = false;
      // Retrying rebuilds a transiently corrupt section and usually recovers, but a page that keeps
      // failing would loop forever on a blank screen, so bound the retries before giving up.
      const bool giveUp = ++pageLoadRetryCount > MAX_PAGE_LOAD_RETRIES;
      // Abandon (not suspend) any active build BEFORE clearing: clearCache deletes the files,
      // and the destructor's suspend would otherwise commit tables into a deleted handle.
      section->abandonBuild();
      section->clearCache();
      section.reset();
      if (giveUp) {
        LOG_ERR("ERS", "Page load retry limit reached, aborting");
        pageLoadRetryCount = 0;  // Reset so a later user-initiated navigation can try afresh
        renderer.clearScreen();
        renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_PAGE_LOAD_ERROR), true, EpdFontFamily::BOLD);
        renderer.displayBuffer();
        showPendingSyncSaveError();
        return;
      }
      requestUpdate();  // Try again after clearing cache
      showPendingSyncSaveError();
      return;
    }
    pageLoadRetryCount = 0;  // Reset the retry counter once a page loads cleanly

    // Collect footnotes from the loaded page
    currentPageFootnotes = std::move(p->footnotes);

    const auto start = millis();
    renderContents(std::move(p), orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft);
    LOG_DBG("ERS", "Rendered page in %dms", millis() - start);
    lastRenderCompleteMs = millis();
    // [2026-11-11 构建取消还原] 记录"最后成功显示的位置"(页面已真实上屏): 构建期 Back 取消时
    //   还原到此处。注意 render() 也会因菜单/书签/截图重绘走到这里, 位置未变时重复记录无害。
    cancelRestoreSpine_ = currentSpineIndex;
    cancelRestorePage_ = section->currentPage;
  }
  // Only persist when the position actually changed. render() also runs on menu,
  // bookmark and screenshot re-renders, and writeAtomic is several FAT ops for 6 bytes.
  // Every real page turn changes currentPage, so progress durability is unaffected.
  if (currentSpineIndex != lastSavedSpineIndex || section->currentPage != lastSavedPage ||
      section->pageCount != lastSavedPageCount) {
    if (saveProgress(currentSpineIndex, section->currentPage, section->estimatedTotalPages())) {
      lastSavedSpineIndex = currentSpineIndex;
      lastSavedPage = section->currentPage;
      lastSavedPageCount = section->estimatedTotalPages();
    }
  }

  showPendingSyncSaveError();

  if (pendingScreenshot) {
    pendingScreenshot = false;
    // [2026-10-16] 截图存到图书自身目录(见 ScreenshotInfo.directory / ScreenshotUtil::buildFilename);
    //   成功后 toast 提示"生成的目录地址"(图书所在文件夹)。
    const std::string shotPath = ScreenshotUtil::takeScreenshot(renderer);
    if (!shotPath.empty()) {
      screenshotToastMsg = std::string("Saved: ") + FsHelpers::extractFolderPath(shotPath);
      screenshotToastTime = millis();
      showScreenshotToast = true;
    }
  }

  if (showBookmarkMessage) {
    GUI.drawPopup(renderer, bookmarkRemoved ? tr(STR_BOOKMARK_REMOVED) : tr(STR_BOOKMARK_ADDED));
  }

  if (showDictionaryMessage) {
    GUI.drawPopup(renderer, tr(STR_DICT_NO_DICT_SET));
  }

  // [2026-10-16] 截图成功 toast: 显示截图落盘的目录地址(图书自身目录)
  if (showScreenshotToast) {
    GUI.drawPopup(renderer, screenshotToastMsg.c_str());
  }

  // [2026-11-13 用户指令] "已经是最后一页" toast: 最后一页按下一页时由 pageTurn()/跳章分支置位
  if (showLastPageMessage) {
    GUI.drawPopup(renderer, tr(STR_ALREADY_LAST_PAGE));
  }
}

bool EpubReaderActivity::applyDeferredReposition() {
  if (cachedChapterTotalPageCount == 0 || !section || section->isBuilding()) {
    return false;
  }
  bool changed = false;
  // Only remap when the chapter actually re-paginated (e.g. after a settings change). A plain
  // resume has identical pagination, so section->pageCount == cachedChapterTotalPageCount and
  // nothing moves.
  if (currentSpineIndex == cachedSpineIndex && section->pageCount != cachedChapterTotalPageCount) {
    const float progress = static_cast<float>(section->currentPage) / static_cast<float>(cachedChapterTotalPageCount);
    int newPage = static_cast<int>(progress * static_cast<float>(section->pageCount));
    if (newPage < 0) newPage = 0;
    if (section->pageCount > 0 && newPage >= static_cast<int>(section->pageCount)) {
      newPage = section->pageCount - 1;
    }
    if (newPage != section->currentPage) {
      section->currentPage = newPage;
      changed = true;
    }
  }
  cachedChapterTotalPageCount = 0;  // consumed; don't read cached progress again
  return changed;
}

// [2026-10-27 切页慢修复] 前台重构建期间 _prevFb(52KB 差分基准)按用户指令释放给构建让路;
//   若构建把堆打碎(largest<52KB), scope 析构 ensure 失败 → 置位 prevFbRestorePending_,
//   52KB 基准"暂时丢了"。此时每一页都走 FreeInkDisplay 的 baseless 降级全刷(SOFT 白闪
//   ~600ms) + 字形缓存被压缩到极小预算 → 首次翻页还要按字形逐个从 SD 补载 → 切页 ~2s。
// 【作用】构建结束(loop() 完成/失败分支释放了分页状态内存)后重试恢复:
//   1) 先 renderer.releaseSdCardFontCaches(): 释放字形/advance 缓存, 堆最大连续块回弹
//      (缓存按需重载, 只慢一次首绘);
//   2) display.ensurePrevFrameBuffer(): 重试取回 52KB 基准 → 成功即回到差分快刷。
// 【入参】无(读成员 prevFbRestorePending_)。
// 【返回值】void。失败也安全: 保持 baseless 降级(只慢, 不错), displayBuffer() 兜底不悬空。
void EpubReaderActivity::tryRestorePrevFb() {
  if (!prevFbRestorePending_) return;
  // [2026-10-31 打开即释放 _prevFb] baseless 整会话模式: 本函数无意义(_prevFb 恒为 null, ensure
  //   恒失败), 直接清标志返回, 避免反复日志 "stays baseless until exit"。prevFbRestorePending_
  //   此刻只会是 false(PrevFbReleaseScope 已对 baseless 跳过置位), 此处仅防御性兜底。
  if (display.isBaselessMode()) { prevFbRestorePending_ = false; return; }
  prevFbRestorePending_ = false;
  // 作用: 释放字形位图缓存 + advance 缓存(GfxRenderer.cpp:157), free/largest 立即回弹;
  //   缓存为按需装载, 下一次渲染会自动重新载入用到的字形, 无需手动重建。
  renderer.releaseSdCardFontCaches();
  if (display.ensurePrevFrameBuffer()) {
    LOG_INF("ERS", "prevFb restored after build (font caches released for contiguous block)");
  } else {
    LOG_ERR("ERS", "prevFb restore failed even after releasing font caches; stays baseless until exit");
    prevFbRestorePending_ = true;  // 保留挂起, 下次构建结束再试
  }
}

// [2026-11-07 最终态] 原"动态按需释放"函数 tryPrevFbPressureRelease() 保持删除状态。
//   EPUB 阅读会话恒 baseless: onEnter 无条件 setBaselessMode(true) 释放 52KB _prevFb
//   (2026-11-07 用户指令, 回 10-31 F2 方案), 分类方案(采样/阈值/占比)全部废弃。

bool EpubReaderActivity::saveProgress(int spineIndex, int currentPage, int pageCount) {
  const bool ok = EpubReaderUtils::saveProgress(*epub, spineIndex, currentPage, pageCount);
  // [2026-08-19] 同步已读进度百分比到最近阅读卡片(首页显示进度条/百分比)。
  // 作用: epub->calculateProgress(spineIndex, chapterProgress) 返回 0..1 的全书进度;
  //       chapterProgress = 当前页 / 本章总页数。仅在 pageCount>0 时计算(翻页点保存才有意义,
  //       首次打开传 pageCount=0 时跳过), 与 getScreenshotInfo() 的算法保持一致。
  if (ok && pageCount > 0 && epub) {
    const float chapterProgress = static_cast<float>(currentPage) / static_cast<float>(pageCount);
    int pct = static_cast<int>(epub->calculateProgress(spineIndex, chapterProgress) * 100.0f + 0.5f);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    RECENT_BOOKS.setProgress(epub->getPath(), pct);
  }
  return ok;
}
void EpubReaderActivity::renderContents(std::unique_ptr<Page> page, const int orientedMarginTop,
                                        const int orientedMarginRight, const int orientedMarginBottom,
                                        const int orientedMarginLeft) {
  const auto t0 = millis();
  const int fontId = SETTINGS.getReaderFontId();

  // [2026-11-07 用户指令] 原"前十页采样分类"(图片 EPUB→baseless 黑刷 / 文本 EPUB→差分)
  //   块已整体删除: 分类方案废弃, EPUB 打开即无条件 baseless(onEnter), 阅读期恒白刷。
  //   classificationDone_ 成员一并移除。

  // The image pixel-cache RAM slot lives for exactly one page render (it feeds
  // the BW double-refresh and every grayscale band pass); release it on every
  // exit so nothing stays resident across page turns.
  struct PxcSlotGuard {
    ~PxcSlotGuard() { ImageBlock::releaseRenderCache(); }
  } pxcSlotGuard;

  // [2026-11-16 修复·图片提取 OOM v2] 黑基/baseless 会话 _prevFb=null(52KB 退休), 页面绘制中
  //   途的惰性提取回退堆路径 → InflateStream::init(true) 需 ~43KB 连续块(11KB state+32KB 滑窗),
  //   堆 largest~31KB → malloc 失败 → "Failed to init inflate stream" → 整本图片空白(实机 log)。
  //   修复 = 【渲染前借主帧缓冲】: 此刻帧缓冲尚未开始绘制本页, 把 52KB 借给 buildscratch
  //   (与章节构建 buildLoan 同款机制), 下方 ensureImageCaches(提取 jpg + 解码 .pxc)的
  //   claim(43KB) 零堆命中 —— 零新增堆占用。安全性:
  //   * 借出期间 renderer.frameBuffer=nullptr, 全部绘制调用 no-op; ensureImageCaches
  //     走 cacheOnly(不碰帧缓冲); 借还只是指针置空/复原, 分配永不 free → 不可能碎片化;
  //   * tinfl 解压会写脏主帧缓冲, 无害: 归还即自动 memset 全白(returnBuildStorage), 下方
  //     渲染流程从干净帧缓冲全量重画; 借出期间无任何推屏;
  //   * 已缓存图 ensureCached 内部短路, 无需解码的页面由 hasImagesNeedingDecode 门控零开销;
  //   * 解码耗时(未缓存图 ~0.3-2s/图)从占位屏路径后移到此处, 总时长不变;
  //   * 归还失败(理论不可达)走 silentRestartToReader 静默重启恢复本页(用户指令②, 见下)。
  const auto tImgPass = millis();
  if (page->hasImagesNeedingDecode()) {
    // [2026-11-22 图片解码堆保命] 16 行版实测: 字形缓存(mini ~22KB + overflow 位图 ~15KB)把堆压到
    //   free≈50KB < PNG 解码要求 60KB(PngToFramebufferConverter MIN_FREE_HEAP_FOR_PNG) →
    //   "Not enough heap for PNG decoder" → 插图空白。字形缓存是按需重载型(与构建前释放同一语义),
    //   下方 prewarm 扫描正好紧随其后 → 释放后当页字形自动重载, 零感知。64KB 判据 = PNG 的 60KB
    //   free 要求 + 4KB 余量; 堆充裕时不释放(避免无谓的逐字重载)。
    static constexpr size_t kImageDecodeFontCacheReleaseFloor = 64u * 1024u;
    if (ESP.getFreeHeap() < kImageDecodeFontCacheReleaseFloor) {
      renderer.releaseSdCardFontCaches();
      LOG_INF("ERS", "Released SD font caches before image decode (free %uB < 64KB floor)",
              static_cast<unsigned>(ESP.getFreeHeap()));
    }
    // [2026-11-16 用户指令①] 解析提示 toast: 借帧【之前】先画弹窗并推屏(借出期间 frameBuffer=nullptr
    //   不能推屏), 用户在解码等待期看到 "Parsing images..." 而不是静止的上一页。走黑基 DU 差分
    //   ~410ms 不闪; 正文渲染从 clearScreen 全量重画, 弹窗像素被自然覆盖擦除(黑基无 ghost 前提,
    //   同 showBuildPopup 的 [2026-11-16 黑刷废除] 论证)。
    // 作用: GUI.drawPopup(renderer, text, refresh=true) —— 居中弹窗 + 推屏上屏(showBuildPopup 同款)。
    GUI.drawPopup(renderer, tr(STR_PARSING_IMAGES), /*refresh=*/true);
    // [2026-11-16 用户指令②] 手动借还(不用 FrameBufferLoan RAII): 归还失败分支要接自己的兜底
    //   (silentRestartToReader), 而 FrameBufferLoan::end() 内置的 backstop 是裸 ESP.restart()
    //   (无静默目标标记 → 回主页), 不满足"恢复该页面"语义。pass 内无提前 return/异常(-fno-exceptions),
    //   手动借还不会漏还。
    renderer.releaseFrameBufferForBuild();  // 借主帧缓冲 52KB 给 buildscratch(指针置空, 分配永不 free)
    page->ensureImageCaches(renderer);      // 提取 jpg(claim 43KB 命中借出块) + 解码 .pxc, 已缓存图短路
    if (!renderer.restoreFrameBufferAfterBuild()) {
      // [2026-11-16 用户指令②] 归还失败兜底(理论不可达: returnBuildStorage 无失败路径, false 仅当
      //   主帧缓冲从未分配, begin() 已保证): 静默重启回本书 —— 阅读进度在每次翻页时已落盘
      //   ([ERS] Progress saved), 重启后按 openEpubPath 恢复到当前页。ESP.restart() 不返回。
      LOG_ERR("ERS", "Framebuffer restore failed after image pass - silent restart to reader");
      silentRestartToReader();
      return;  // 静态分析兜底, 不可达
    }
    renderer.clearScreen();  // 归还时 returnBuildStorage 已 memset 全白, 此处幂等再清一次(保险)
    LOG_DBG("ERS", "Pre-render image pass done in %lums", millis() - tImgPass);
  }

  // Font prewarm: scan pass accumulates text, then prewarm, then real render
  auto* fcm = renderer.getFontCacheManager();
  auto scope = fcm->createPrewarmScope();
  page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop);  // scan pass
  scope.endScanAndPrewarm();
  const auto tPrewarm = millis();

  const bool pageHasImages = page->hasImages();
  const bool pageHasImagesNeedingDecode = pageHasImages && page->hasImagesNeedingDecode();
  const bool manualRefreshPending = forcedRefreshPending;
  forcedRefreshPending = false;
  const bool needsTextGrayscale = SETTINGS.textAntiAliasing;
  // [方案B 2026-08-01] 仅当面板真正支持灰度时才进入灰度 pass。SSD1680/E39P1 是纯
  // B/W 面板(supportsGrayscale()=false)，若进灰度 fallback 其 copyGrayscale*/
  // displayGrayBuffer 均为空操作，只剩 clearScreen(0x00) 全黑。故在此与
  // renderer.supportsGrayscale() 取与，纯 B/W 面板直接走已渲染好的 B/W 帧。
  const bool needsAnyGrayscale = (needsTextGrayscale || pageHasImages) && renderer.supportsGrayscale();
  const bool tiledGrayscale = needsAnyGrayscale && renderer.supportsStripGrayscale();
  // Whole-plane buffering only pays when the BW refresh genuinely runs async
  // underneath it; on blocking panels (X3) it would just spend ~50 KB for the
  // identical serial timing. Image pages take the blocking double-FAST path
  // below (no async refresh is ever started), so they'd spend the buffers with
  // nothing in flight to overlap.
  const bool overlapRefresh = tiledGrayscale && renderer.supportsAsyncRefresh() && !pageHasImages;
  auto renderGrayscalePass = [&]() {
    if (needsTextGrayscale) {
      page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop);
    } else {
      page->renderImages(renderer, fontId, orientedMarginLeft, orientedMarginTop);
    }
  };

  // [2026-09-30 翻页黑闪优化] 占位屏推屏只在"这一帧真的有东西可看"时才值得:
  //   纯图片页(无文字)推占位屏 = 推一帧几乎全白的画面(只有图框), 用户看不到任何信息,
  //   却要付一次全屏刷新(~400ms) + 一次可见闪动; 像"PDF 转图片"这类整本每页都是图片的
  //   书, 每次翻页都白闪一次。故仅当 ①占位屏上有文字/分隔线, 或 ②本次要跑灰度分带 pass
  //   (需要占位屏先落一帧干净基底) 时才推; 否则只渲染不推屏, 直接进入下面的正式渲染。
  //   代价: 纯图片页从按键到出图有一段解码等待(命中 .pxc 缓存时仅几十 ms), 换来整页刷新
  //   次数 3~4 次 -> 1 次。
  if (pageHasImagesNeedingDecode) {
    page->renderWithImagePlaceholders(renderer, fontId, orientedMarginLeft, orientedMarginTop);
    renderStatusBar();
    if (page->hasNonImageContent() || needsAnyGrayscale) {
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    }
    renderer.clearScreen();  // 无论是否推屏都要清掉占位框, 避免残留到正式帧
  }

  page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop);
  renderStatusBar();
  const auto tBwRender = millis();

  // [2026-09-30 翻页黑闪优化] 整段"双次 FAST + 图片区留白"只为【灰度分带 pass】铺路(见下方注释:
  //   HALF 会把粒子压得太死, 灰度 LUT 无法再调整)。e39p1 这类纯 B/W 面板
  //   (BoardConfig::ACTIVE.enable4Gray=false -> renderer.supportsGrayscale()=false)根本不会跑
  //   灰度 pass, 这段逻辑就只是【多两次全屏刷新 + 两次可见闪动】——实测翻一页图片页要
  //   3 次物理刷新(占位 DU / 留白 GC / 出图 DU), 且末尾 pagesUntilFullRefresh=1 还让下一页
  //   再 GC 全清一次, 即用户看到的"翻一张图黑闪好几次"。故加 needsAnyGrayscale 门控:
  //   无灰度 pass 时图片页与普通页同路径, 走 displayWithRefreshCycle 单次 DU 差分推屏。
  if (pageHasImages && needsAnyGrayscale) {
    // Double FAST_REFRESH with selective image blanking (pablohc's technique):
    // HALF_REFRESH sets particles too firmly for the grayscale LUT to adjust.
    // Instead, blank only the image area and do two fast refreshes.
    // Step 1: Display page with image area blanked (text appears, image area white)
    // Step 2: Re-render with images and display again (images appear clean)
    int16_t imgX, imgY, imgW, imgH;
    if (page->getImageBoundingBox(imgX, imgY, imgW, imgH)) {
      // Image pages intentionally bypass the regular refresh cadence. Preserve
      // the manual clean pass before their double-FAST grayscale pipeline.
      if (manualRefreshPending) {
        renderer.displayBuffer(HalDisplay::FAST_REFRESH);
      }
      renderer.fillRect(imgX + orientedMarginLeft, imgY + orientedMarginTop, imgW, imgH, false);
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);

      // Re-render page content to restore images into the blanked area
      // Status bar is not re-rendered here to avoid reading stale dynamic values (e.g. battery %)
      page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop);
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    } else {
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    }
    // The image's own page is handled above and doesn't count toward the full
    // refresh cadence. But the grayscale pass below leaves gray charge in the
    // image region that a plain fast diff on the *next* page can't clear, so
    // text there ghosts gray (#2190). Force the next ordinary page onto the
    // HALF ghost-cleanup path, which drives every pixel to its target
    // regardless of residue.
    // [2026-11-16 用户指令·黑刷废除] 原 pagesUntilFullRefresh=1(图片页 ghost 清理 #2190)已删除
    //   —— #2190 的前提是"_prevFb 上一帧差分清不掉图片残灰"; 黑基模式 old RAM(0x10)恒为常量黑,
    //   下一页 DU 以黑为基准全量驱动, 图片区域残灰不存在该前提。若实机复现图片残灰, 恢复本行。
  } else {
    // Async form: start the waveform and return so the grayscale plane rendering
    // below overlaps the panel's refresh time instead of following it.
    ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh, overlapRefresh);
  }
  const auto tDisplay = millis();

  // Tiled grayscale: render each plane band-by-band, leaving the BW
  // framebuffer intact so no full-frame storeBwBuffer is needed; controller
  // RAM is re-synced from the live framebuffer afterward. The page is
  // re-rendered ceil(H/STRIP_ROWS) times per plane, but renderCharImpl culls
  // out-of-band glyphs before decode so the cost stays close to one render.
  // Both text (drawPixel) and images (DirectPixelWriter) honor the active
  // strip target. When the BW refresh above went out async, the plane
  // rendering below overlaps the panel's refresh time; only the controller
  // RAM writes wait for BUSY.
  if (tiledGrayscale) {
    constexpr int STRIP_ROWS = 80;
    const int gh = renderer.getDisplayHeight();
    const int gwBytes = renderer.getDisplayWidthBytes();
    const size_t planeBytes = static_cast<size_t>(gwBytes) * gh;

    // Render one plane band-by-band into a whole-plane buffer without touching
    // the controller, so it can run while the refresh is still in flight.
    auto renderPlaneToBuffer = [&](const bool lsbPlane, uint8_t* buf) {
      renderer.setRenderMode(lsbPlane ? GfxRenderer::GRAYSCALE_LSB : GfxRenderer::GRAYSCALE_MSB);
      for (int y = 0; y < gh; y += STRIP_ROWS) {
        const int rows = (gh - y < STRIP_ROWS) ? (gh - y) : STRIP_ROWS;
        renderer.beginStripTarget(buf + static_cast<size_t>(y) * gwBytes, y, rows);
        renderer.clearScreen(0x00);
        renderGrayscalePass();
        renderer.endStripTarget();
      }
    };

    // Tiered on heap pressure: two plane buffers hide both plane renders
    // inside the refresh wait; one hides the LSB render (its buffer is reused
    // for MSB after streaming); none falls back to the strip-scratch flow with
    // no overlap. Each buffer is only attempted when it leaves ~60 KB free so
    // the pass never starves concurrent allocations: the next page re-render
    // allocates through throwing std::string paths that abort() on OOM under
    // -fno-exceptions, so a plane buffer that "fits" but eats the render
    // headroom is worse than the strip fallback. Blocking panels skip the
    // buffers entirely (nothing to overlap).
    constexpr size_t PLANE_BUF_HEADROOM = 60000;
    // Free-heap alone ignores fragmentation: taking the largest block for a
    // plane can leave only slivers behind even when total headroom looks fine.
    // Require the block to fit the plane with 16 KB contiguous to spare, which
    // also keeps the advance-table batch scratch viable mid-render (same
    // rationale as BACKGROUND_BUILD_MIN_MAX_ALLOC).
    constexpr size_t PLANE_BUF_MAX_ALLOC_RESERVE = 16 * 1024;
    const auto planeBufFits = [planeBytes] {
      return ESP.getFreeHeap() >= planeBytes + PLANE_BUF_HEADROOM &&
             ESP.getMaxAllocHeap() >= planeBytes + PLANE_BUF_MAX_ALLOC_RESERVE;
    };
    auto lsbPlaneBuf = (overlapRefresh && planeBufFits()) ? makeUniqueNoThrow<uint8_t[]>(planeBytes) : nullptr;
    auto msbPlaneBuf = (lsbPlaneBuf && planeBufFits()) ? makeUniqueNoThrow<uint8_t[]>(planeBytes) : nullptr;

    if (lsbPlaneBuf) {
      renderPlaneToBuffer(true, lsbPlaneBuf.get());
      if (msbPlaneBuf) renderPlaneToBuffer(false, msbPlaneBuf.get());
      const auto tGrayRender = millis();

      renderer.waitRefreshComplete();
      const auto tWait = millis();

      renderer.writeGrayscalePlaneStrip(true, lsbPlaneBuf.get(), 0, gh);
      if (msbPlaneBuf) {
        renderer.writeGrayscalePlaneStrip(false, msbPlaneBuf.get(), 0, gh);
      } else {
        renderPlaneToBuffer(false, lsbPlaneBuf.get());
        renderer.writeGrayscalePlaneStrip(false, lsbPlaneBuf.get(), 0, gh);
      }
      const auto tGrayWrite = millis();

      renderer.setRenderMode(GfxRenderer::BW);
      renderer.displayGrayBuffer();
      const auto tGrayDisplay = millis();

      // BW framebuffer is intact; re-sync controller RAM for the next
      // differential page turn directly from it.
      renderer.cleanupGrayscaleWithFrameBuffer();
      const auto tEnd = millis();

      LOG_DBG("ERS",
              "Page render (tiled async): prewarm=%lums bw_render=%lums display=%lums gray_render=%lums "
              "wait=%lums gray_write=%lums gray_display=%lums cleanup=%lums total=%lums (planes buffered: %d)",
              tPrewarm - t0, tBwRender - tPrewarm, tDisplay - tBwRender, tGrayRender - tDisplay, tWait - tGrayRender,
              tGrayWrite - tWait, tGrayDisplay - tGrayWrite, tEnd - tGrayDisplay, tEnd - t0, msbPlaneBuf ? 2 : 1);
    } else {
      // Per-strip scratch tier: blocking panels (X3) and the OOM fallback.
      // The strip writes below need the panel idle, so wait out any pending
      // async refresh first (no-op on blocking panels).
      auto scratch = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(gwBytes) * STRIP_ROWS);
      renderer.waitRefreshComplete();
      if (!scratch) {
        LOG_ERR("ERS", "OOM: grayscale strip scratch (%d bytes); skipping AA this page", gwBytes * STRIP_ROWS);
        if (overlapRefresh) {
          // The BW refresh ran the shadow-free async path, so controller RAM's
          // differential baseline was never rebuilt. Even with AA skipped it must
          // be re-synced from the intact BW framebuffer, or the next differential
          // update diffs against stale contents.
          renderer.cleanupGrayscaleWithFrameBuffer();
        }
      } else {
        // Bands may be streamed in any order: X4 windows each via setRamArea,
        // X3 via PTL.
        renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
        for (int y = 0; y < gh; y += STRIP_ROWS) {
          const int rows = (gh - y < STRIP_ROWS) ? (gh - y) : STRIP_ROWS;
          renderer.beginStripTarget(scratch.get(), y, rows);
          renderer.clearScreen(0x00);
          renderGrayscalePass();
          renderer.endStripTarget();
          renderer.writeGrayscalePlaneStrip(true, scratch.get(), y, rows);
        }
        const auto tGrayLsb = millis();

        // MSB plane.
        renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
        for (int y = 0; y < gh; y += STRIP_ROWS) {
          const int rows = (gh - y < STRIP_ROWS) ? (gh - y) : STRIP_ROWS;
          renderer.beginStripTarget(scratch.get(), y, rows);
          renderer.clearScreen(0x00);
          renderGrayscalePass();
          renderer.endStripTarget();
          renderer.writeGrayscalePlaneStrip(false, scratch.get(), y, rows);
        }
        const auto tGrayMsb = millis();

        renderer.setRenderMode(GfxRenderer::BW);
        renderer.displayGrayBuffer();
        const auto tGrayDisplay = millis();

        // BW framebuffer is intact; re-sync controller RAM for the next
        // differential page turn directly from it.
        renderer.cleanupGrayscaleWithFrameBuffer();
        const auto tCleanup = millis();

        const auto tEnd = millis();
        LOG_DBG("ERS",
                "Page render (tiled): prewarm=%lums bw_render=%lums display=%lums gray_lsb=%lums "
                "gray_msb=%lums gray_display=%lums cleanup=%lums total=%lums",
                tPrewarm - t0, tBwRender - tPrewarm, tDisplay - tBwRender, tGrayLsb - tDisplay, tGrayMsb - tGrayLsb,
                tGrayDisplay - tGrayMsb, tCleanup - tGrayDisplay, tEnd - t0);
      }
    }
  } else {
    // Fallback path for a controller without strip support. grayscale rendering
    // TODO: Only do this if font supports it
    if (needsAnyGrayscale) {
      // Save the BW frame before the grayscale passes overwrite it, restore
      // after. Only needed when grayscale actually renders.
      if (!renderer.storeBwBuffer()) {
        LOG_ERR("ERS", "Failed to store BW buffer for grayscale render; skipping grayscale this page");
        const auto tEnd = millis();
        LOG_DBG("ERS", "Page render: prewarm=%lums bw_render=%lums display=%lums total=%lums", tPrewarm - t0,
                tBwRender - tPrewarm, tDisplay - tBwRender, tEnd - t0);
        return;
      }
      const auto tBwStore = millis();

      renderer.clearScreen(0x00);
      renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
      renderGrayscalePass();
      renderer.copyGrayscaleLsbBuffers();
      const auto tGrayLsb = millis();

      // Render and copy to MSB buffer
      renderer.clearScreen(0x00);
      renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
      renderGrayscalePass();
      renderer.copyGrayscaleMsbBuffers();
      const auto tGrayMsb = millis();

      // display grayscale part
      renderer.displayGrayBuffer();
      const auto tGrayDisplay = millis();
      renderer.setRenderMode(GfxRenderer::BW);
      renderer.restoreBwBuffer();
      const auto tBwRestore = millis();

      const auto tEnd = millis();
      LOG_DBG("ERS",
              "Page render: prewarm=%lums bw_render=%lums display=%lums bw_store=%lums "
              "gray_lsb=%lums gray_msb=%lums gray_display=%lums bw_restore=%lums total=%lums",
              tPrewarm - t0, tBwRender - tPrewarm, tDisplay - tBwRender, tBwStore - tDisplay, tGrayLsb - tBwStore,
              tGrayMsb - tGrayLsb, tGrayDisplay - tGrayMsb, tBwRestore - tGrayDisplay, tEnd - t0);
    } else {
      // No text AA and no images: BW frame already displayed above, no grayscale
      // to render, so no save/restore.
      const auto tEnd = millis();
      LOG_DBG("ERS", "Page render: prewarm=%lums bw_render=%lums display=%lums total=%lums", tPrewarm - t0,
              tBwRender - tPrewarm, tDisplay - tBwRender, tEnd - t0);
    }
  }
}

void EpubReaderActivity::renderStatusBar() const {
  // Calculate progress in book. Use the estimated total while a giant spine is still building so
  // "page X of Y" and the progress bar don't read off the small build watermark.
  const float pageCount = section->estimatedTotalPages();
  // [2026-09-08 防御] section->currentPage 理论上应 >= 0, 但历史/新代码路径下偶有越界(已知个例: 切章节
  //   竞态, TOC 跳转 nextPageNumber 未钳)。snprintf 拿负值会直接打 "-2/598" 之类给用户, 看起来很糟。
  //   这里在显示前先把 currentPage 钳到 [1, pageCount]; 越界时打 LOG_DBG 留痕, 等根因定位后这条防御可移除。
  int currentPage = section->currentPage + 1;
  if (currentPage < 1 || (pageCount > 0 && currentPage > pageCount)) {
    LOG_DBG("ERS", "renderStatusBar: out-of-range currentPage=%d pageCount=%.0f spine=%d, clamping",
            currentPage, static_cast<double>(pageCount), currentSpineIndex);
    if (currentPage < 1) currentPage = 1;
    if (pageCount > 0 && currentPage > pageCount) currentPage = static_cast<int>(pageCount);
  }
  const float sectionChapterProg = (pageCount > 0) ? (static_cast<float>(currentPage) / pageCount) : 0;
  const float bookProgress = epub->calculateProgress(currentSpineIndex, sectionChapterProg) * 100;

  std::string title;

  // [2026-11-23 用户指令·阅读页状态栏三段式] 左=电池(加大)+百分比, 中=章节名, 右=页码(见
  //   BaseTheme::drawReaderStatusBar)。textYOffset=10: 页码离屏底间隙 +10px(经 textYOffset
  //   上移, 正文下边距不影响状态栏几何)。
  int textYOffset = 10;

  // [迭代11 用户指令] 中部恒显示当前章节名: TOC 命中取章节标题, 未命中回退书名。自动翻页模式
  //   不再用 "自动翻页: Ns" 覆盖标题文字(用户明确反对); 该模式自身的翻页状态由翻页行为本身体现。
  const int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
  if (tocIndex != -1) {
    const auto tocItem = epub->getTocItem(tocIndex);
    title = tocItem.title;
  }
  if (title.empty()) {
    title = epub->getTitle();
  }

  // 无状态栏/仅进度条布局时额外下移保护(沿用原逻辑, 防章节名与正文/进度条重叠)
  if (automaticPageTurnActive) {
    const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();
    if (statusBarHeight == 0 || statusBarHeight == UITheme::getInstance().getProgressBarHeight()) {
      textYOffset += UITheme::getInstance().getMetrics().statusBarVerticalMargin;
    }
  }

  // chapterProgress=sectionChapterProg: 章进度模式下按"当前章节的页进度"计算进度条。
  GUI.drawReaderStatusBar(renderer, bookProgress, currentPage, pageCount, title, textYOffset,
                          currentPageBookmarked, section->isBuilding(), sectionChapterProg);
}

void EpubReaderActivity::navigateToHref(const std::string& hrefStr, const bool savePosition) {
  if (!epub) return;

  // Push current position onto saved stack
  if (savePosition && section && footnoteDepth < MAX_FOOTNOTE_DEPTH) {
    savedPositions[footnoteDepth] = {currentSpineIndex, section->currentPage};
    footnoteDepth++;
    LOG_DBG("ERS", "Saved position [%d]: spine %d, page %d", footnoteDepth, currentSpineIndex, section->currentPage);
  }

  // Extract fragment anchor (e.g. "#note1" or "chapter2.xhtml#note1")
  std::string anchor;
  const auto hashPos = hrefStr.find('#');
  if (hashPos != std::string::npos && hashPos + 1 < hrefStr.size()) {
    anchor = hrefStr.substr(hashPos + 1);
  }

  // Check for same-file anchor reference (#anchor only)
  bool sameFile = !hrefStr.empty() && hrefStr[0] == '#';

  int targetSpineIndex;
  if (sameFile) {
    targetSpineIndex = currentSpineIndex;
  } else {
    targetSpineIndex = epub->resolveHrefToSpineIndex(hrefStr);
  }

  if (targetSpineIndex < 0) {
    LOG_DBG("ERS", "Could not resolve href: %s", hrefStr.c_str());
    if (savePosition && footnoteDepth > 0) footnoteDepth--;  // undo push
    return;
  }

  {
    RenderLock lock(*this);
    pendingAnchor = std::move(anchor);
    currentSpineIndex = targetSpineIndex;
    nextPageNumber = 0;
    section.reset();
  }
  requestUpdate();
  LOG_DBG("ERS", "Navigated to spine %d for href: %s", targetSpineIndex, hrefStr.c_str());
}

void EpubReaderActivity::restoreSavedPosition() {
  if (footnoteDepth <= 0) return;
  footnoteDepth--;
  const auto& pos = savedPositions[footnoteDepth];
  LOG_DBG("ERS", "Restoring position [%d]: spine %d, page %d", footnoteDepth, pos.spineIndex, pos.pageNumber);

  {
    RenderLock lock(*this);
    currentSpineIndex = pos.spineIndex;
    nextPageNumber = pos.pageNumber;
    section.reset();
  }
  requestUpdate();
}

void EpubReaderActivity::loadCachedBookmarks() {
  cachedBookmarks.clear();
  if (cachedBookmarks.capacity() < initialBookmarkCacheCapacity) {
    cachedBookmarks.reserve(initialBookmarkCacheCapacity);
  }
  if (!epub) {
    currentPageBookmarked = false;
    return;
  }

  BookmarkFile::load(epub->getPath(), cachedBookmarks);
  updateBookmarkFlag();
}

void EpubReaderActivity::addBookmark() {
  if (!section || !epub) {
    return;
  }
  LOG_DBG("ERS", "Toggle bookmark at spine %d, page %d", currentSpineIndex, section ? section->currentPage : -1);
  int currentPage;
  int pageCount;
  {
    RenderLock lock(*this);
    pageCount = section->estimatedTotalPages();
    currentPage = section->currentPage;
  }

  SavedProgressPosition progress = ProgressMapper::toSavedProgress(epub, getCurrentPosition());
  const ProgressRange pageRange = getPageProgressRange(epub, currentSpineIndex, currentPage, pageCount);

  const size_t bookmarkCountBeforeToggle = cachedBookmarks.size();
  cachedBookmarks.erase(std::remove_if(cachedBookmarks.begin(), cachedBookmarks.end(),
                                       [&](const BookmarkEntry& b) {
                                         return bookmarkMatchesProgress(b, currentSpineIndex, currentPage, pageCount,
                                                                        pageRange);
                                       }),
                        cachedBookmarks.end());
  if (cachedBookmarks.size() != bookmarkCountBeforeToggle) {
    bookmarkRemoved = true;
    currentPageBookmarked = false;
  } else {
    std::string pageText;
    if (currentPage >= 0 && currentPage < pageCount) {
      pageText = section->getTextFromSectionFile();
    }
    BookmarkEntry entry;
    entry.percentage = progress.percentage;
    entry.xpath = progress.xpath;
    entry.summary = BookmarkUtil::sanitizeBookmarkSummary(pageText);
    entry.computedSpineIndex = currentSpineIndex;
    entry.computedChapterPageCount = pageCount;
    entry.computedChapterProgress = currentPage;
    cachedBookmarks.insert(cachedBookmarks.begin(), entry);
    bookmarkRemoved = false;
    currentPageBookmarked = true;
  }

  if (!BookmarkFile::save(epub->getPath(), cachedBookmarks)) {
    LOG_ERR("ERS", "Failed to save bookmarks");
  }
  requestUpdate();
}

void EpubReaderActivity::updateBookmarkFlag() {
  if (!section || !epub || cachedBookmarks.empty()) {
    currentPageBookmarked = false;
    return;
  }
  const int pageCount = section->estimatedTotalPages();
  const ProgressRange pageRange = getPageProgressRange(epub, currentSpineIndex, section->currentPage, pageCount);
  currentPageBookmarked = std::any_of(cachedBookmarks.begin(), cachedBookmarks.end(), [&](const BookmarkEntry& b) {
    return bookmarkMatchesProgress(b, currentSpineIndex, section->currentPage, pageCount, pageRange);
  });
}

uint32_t EpubReaderActivity::loadReadingSeconds() const {
  if (!epub) return 0;
  const std::string path = epub->getCachePath() + "/reading_time.bin";
  HalFile f;
  // 作用: Storage.openFileForRead(tag, path, HalFile&) —— 以只读打开 SD 文件; 不存在返回 false。
  if (Storage.openFileForRead("ERS", path.c_str(), f)) {
    uint8_t data[4] = {0, 0, 0, 0};
    if (f.read(data, 4) == 4) {
      f.close();
      // 4 字节小端: byte0=LSB ... byte3=MSB
      return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
             (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
    }
    f.close();
  }
  return 0;
}

void EpubReaderActivity::saveReadingSeconds(uint32_t totalSeconds) {
  if (!epub) return;
  const std::string path = epub->getCachePath() + "/reading_time.bin";
  HalFile f;
  // 作用: Storage.openFileForWrite(tag, path, HalFile&) —— 以覆盖写打开 SD 文件(不存在则创建)。
  if (!Storage.openFileForWrite("ERS", path.c_str(), f)) {
    LOG_ERR("ERS", "Failed to open reading_time.bin for write");
    return;
  }
  const uint8_t data[4] = {static_cast<uint8_t>(totalSeconds & 0xFF),
                            static_cast<uint8_t>((totalSeconds >> 8) & 0xFF),
                            static_cast<uint8_t>((totalSeconds >> 16) & 0xFF),
                            static_cast<uint8_t>((totalSeconds >> 24) & 0xFF)};
  if (f.write(data, 4) != 4) {
    LOG_ERR("ERS", "Failed to write reading_time.bin");
  }
  f.close();
}

ScreenshotInfo EpubReaderActivity::getScreenshotInfo() const {
  ScreenshotInfo info;
  info.readerType = ScreenshotInfo::ReaderType::Epub;
  if (epub) {
    snprintf(info.title, sizeof(info.title), "%s", epub->getTitle().c_str());
    info.spineIndex = currentSpineIndex;
    // [2026-10-16] 填图书目录: 截图落到本书自身目录(FsHelpers::extractFolderPath 取 epub 文件父目录)
    const std::string dir = FsHelpers::extractFolderPath(epub->getPath());
    snprintf(info.directory, sizeof(info.directory), "%s", dir.c_str());
  }
  if (section) {
    info.currentPage = section->currentPage + 1;
    info.totalPages = section->estimatedTotalPages();
    if (epub && epub->getBookSize() > 0 && info.totalPages > 0) {
      const float chapterProgress = static_cast<float>(section->currentPage) / static_cast<float>(info.totalPages);
      int pct = static_cast<int>(epub->calculateProgress(currentSpineIndex, chapterProgress) * 100.0f + 0.5f);
      if (pct < 0) pct = 0;
      if (pct > 100) pct = 100;
      info.progressPercent = pct;
    }
  }
  return info;
}

CrossPointPosition EpubReaderActivity::getCurrentPosition() const {
  const int currentPage = section ? section->currentPage : nextPageNumber;
  const int totalPages = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;
  std::optional<uint16_t> paragraphIndex;
  if (section && currentPage >= 0 && currentPage < section->pageCount) {
    const uint16_t paragraphPage =
        currentPage > 0 ? static_cast<uint16_t>(currentPage - 1) : static_cast<uint16_t>(currentPage);
    if (const auto pIdx = section->getParagraphIndexForPage(paragraphPage)) {
      paragraphIndex = *pIdx;
    }
  }

  CrossPointPosition localPos = {currentSpineIndex, currentPage, totalPages};
  if (paragraphIndex.has_value()) {
    localPos.paragraphIndex = *paragraphIndex;
    localPos.hasParagraphIndex = true;
  }
  return localPos;
}
