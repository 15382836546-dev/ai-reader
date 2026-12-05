#include "ReaderActivity.h"

#include <FsHelpers.h>
#include <HalDisplay.h>   // 全局 display: releasePrevFrameBuffer()/PDF load 前回收 _prevFb(52KB)给 xref 连续分配
#include <HalStorage.h>
#include <I18n.h>
#include <Memory.h>

#include <esp_heap_caps.h>  // heap_caps_get_free_size/largest_free_block: _prevFb 释放前后堆水位日志

#include <optional>
#include <string_view>  // detectCjkFontFamily 采样零拷贝传参(不再为采样构造 std::string, 低堆下 new 抛 bad_alloc 会致命)

#include <cstdlib>    // free(): 释放 Epub::readItemContentsToBytes 的 malloc 缓冲
#include <cstring>    // strncpy(): 写入 SETTINGS.sdFontFamilyName
#include <Utf8.h>     // utf8NextCodepoint(): 遍历 UTF-8 码点做语言探测

#include "CrossPointSettings.h"
#include <Arduino.h>  // delay(): "正在跳转"弹窗上屏后等 e-ink 物理刷新完成再软重启
#include "Epub.h"
#include "EpubReaderActivity.h"
#include "Mobi.h"  // 旧版 MOBI 解析器: 解 MOBI 重组临时 EPUB 后复用 Epub 渲染管线
#include "NvsStore.h"         // NvsStore::instance().setReopenFile(11/12/13, path): EPUB 开书失败静默重启前写续开记录(重开本书), 供重启后 main.cpp 路由读取
#include "SilentRestart.h"    // silentRestart(): 软重启整理堆碎片并跳过启动屏, 按 reopenType 恢复界面
#include <ZipFile.h>  // ZipFile::isValid(): 复用 MOBI 重组临时 EPUB 前判活, 防读到残缺缓存
#include "Pdf.h"   // PDF 解析器: 保版式渲染(图像 + 按原坐标定位的文字)
#include "PdfReaderActivity.h"
#include "SdCardFontSystem.h"
#include "Txt.h"
#include "TxtReaderActivity.h"
#include "Xtc.h"
#include "XtcReaderActivity.h"
#include "activities/util/BmpViewerActivity.h"
#include "activities/util/ImageViewerActivity.h"
#include "activities/util/FullScreenMessageActivity.h"
#include "activities/util/EmptyActivity.h"  // [2026-11-11 进书堆闸] 跳板页: 标题=书名, 上屏后静默重启重开本书
#include "RecentBooksStore.h"               // [2026-11-11 进书堆闸] RECENT_BOOKS.getDataFromBook(): 跳板页标题取书名(未收录退文件名)
#include "components/UITheme.h"
#include "network/ReadProgressReporter.h"  // 阅读时长上报: 打开书时记起点

bool ReaderActivity::isMobiFile(const std::string& path) { return FsHelpers::hasMobiExtension(path); }

bool ReaderActivity::isXtcFile(const std::string& path) { return FsHelpers::hasXtcExtension(path); }

bool ReaderActivity::isTxtFile(const std::string& path) {
  return FsHelpers::hasTxtExtension(path) ||
         FsHelpers::hasMarkdownExtension(path);  // Treat .md as txt files (until we have a markdown reader)
}

bool ReaderActivity::isPdfFile(const std::string& path) { return FsHelpers::hasPdfExtension(path); }

bool ReaderActivity::isBmpFile(const std::string& path) { return FsHelpers::hasBmpExtension(path); }

bool ReaderActivity::isImageFile(const std::string& path) {
  // png / jpg / jpeg -> 走图片查看器; 复用 SleepActivity 的 CoverImage 直写帧缓冲解码(按 magic 嗅探)。
  // 注意: 不要在这里收 .bmp(.bmp 由 BmpViewerActivity 的 Bitmap 解析覆盖)。
  return FsHelpers::hasPngExtension(path) || FsHelpers::hasJpgExtension(path);
}

int ReaderActivity::initialRefreshCountdown() const {
  if (!allowFastInitialRefresh) return 0;

  const int refreshFrequency = SETTINGS.getRefreshFrequency();
  return refreshFrequency > 1 ? refreshFrequency : 2;
}

// =====================================================================
//  silentRestartToReopenEpub —— EPUB/MOBI 开书失败 → 静默重启重开本书
//  【作用】ReaderActivity::onEnter 里 loadEpub()/loadMobi() 返回 nullptr
//         (EPUB 对象分配失败 / 容器解析或 load 失败: 低堆 OOM、SD 读失败、
//          重建索引时 32KB inflate 滑窗拿不到连续块等)时, 不再 onGoBack()
//         退回上一界面, 而是复用 TXT 的"开书失败 → 静默重启重开"机制
//         (TxtReaderActivity::initializeReader 同款): 写续开记录
//         (type 11/12/13 = 原来源界面 FileBrowser/RecentBooks/其它 + 本书路径)
//         → 弹"正在跳转" → 软重启。重启后 main.cpp type 11/12/13 路由按扩展名
//         分派重开本书(格式无关), 堆全新后重开成功率大增。防循环由该路由的
//         txtBuildRestart* 预算兜底(连续超 TXT_BUILD_RESTART_MAX=3 回主页,
//         与 TXT 开书失败共用同一预算; 文件已删的记录会被路由的 SD 守卫直接
//         送回主页, 不会空转)。
//  【入参】renderer —— 全局渲染器引用(Activity::renderer, 用于画弹窗)。
//          path —— 本书 SD 卡绝对路径(写入 NVS 续开记录, 重启后按它重开)。
//  【返回值】无(void); silentRestart() → ESP.restart() 后不返回。
// =====================================================================
static void silentRestartToReopenEpub(GfxRenderer& renderer, const std::string& path) {
  // 作用: ActivityManager::readerReopenType() —— 把 goToReader 注入的来源标记映射为
  //       NVS reopen_type: 7(文件浏览器)/8(最近阅读)/9(其它入口); +4 映射为
  //       11/12/13 = "重开本书"(main.cpp 路由按此三分派: 还原 readerOrigin_ 后重开)。
  const uint8_t reopenType =
      static_cast<uint8_t>(activityManager.readerReopenType() + 4);  // 7/8/9(回上一级) -> 11/12/13(重开本书)
  // 作用: NvsStore::instance().setReopenFile(type, path) —— 续开记录写入 NVS(软重启不丢)
  NvsStore::instance().setReopenFile(reopenType, path);
  GUI.drawPopup(renderer, tr(STR_JUMPING));  // 自行刷屏, 明示"正在跳转"(重启全程 ~2s 屏幕保留旧画面)
  delay(1200);                               // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏可见
  // 作用: silentRestart() —— 置 SILENT_REBOOT 魔数 + ESP.restart() 软重启(整理堆碎片, 不返回)
  silentRestart();
}

// =====================================================================
//  [2026-11-11 进书堆闸·FLASH_SOFT_DU 专属] 常量与辅助
// =====================================================================
// kReaderEntryHeapGateEpubBytes —— EPUB/PDF/XTC 等格式的进书闸阈值(用户拍板 60KB):
//   FLASH_SOFT_DU 下 EPUB 整会话 baseless, _prevFb(52KB) 退休 → 图片惰性提取失去
//   "借 _prevFb 零堆成本"通道, DEFLATED 压缩图的 InflateStream::init(true) 需
//   ~43KB 连续块(32KB 滑窗+~11KB 状态, 见 Epub.cpp:646 注释)必须从堆上拿, 叠加
//   4KB 流式读缓冲 + ~5KB 渲染期并发小分配余量 ≈ 52KB; 60KB = 52KB 再加会话中段
//   碎片缓冲。低于此线开书, DEFLATED 图片会整本失效(largest 41.9KB 实证失败,
//   本会话该图永久 placeholder)。章节跳转/选章/书签/纯文字实测 30.9KB 即健康,
//   不构成阈值约束 —— 闸门只在开书这一"下一秒就要大块内存"的边界检查。
//   [2026-11-30 用户指令·EPUB 开书必重启] 本阈值已不再用作 EPUB 的"过闸直开"判定:
//   非 TXT 格式改为【每次开书都】跳板+静默重启(见 onEnter gateTriggered 注释),
//   本常量仅保留作 readerEntryHeapGateFor 的非 TXT 分派值(与 TXT 常量区分扩展名)。
static constexpr size_t kReaderEntryHeapGateEpubBytes = 60u * 1024u;

// kReaderEntryHeapGateTxtBytes —— TXT/Markdown 的进书闸阈值(用户拍板 30KB):
//   TXT 没有 EPUB 的 43KB inflate 硬块, 索引体系经 2026-10-26/27 改造后大块需求已
//   结构性消除, 全链路最大连续块 = SD 字体加载 ~15KB(fullIntervals ~12KB + kern
//   类表 ~2.3KB/style)。其余各场景峰值(TxtReaderActivity.cpp 实测):
//   · 开书·缓存命中大书(>1024 页): ≈0 —— SD 驻留模式 pageOffsets 恒空, 读回校验
//     逐条 4B 扫描(:2120-2146), 零大块;
//   · 开书·缓存命中小书(≤1024 页): ≤4KB —— RAM 表一次性 reserve(kSdResidentIndexBytes
//     =4KB 驻留阈值, TxtReaderActivity.h:70);
//   · 开书/续建·流式构建: ~1KB —— sdAppendBuf_ 上限 256 页×4B(kSdAppendFlushPages=256,
//     :753-754), 边写边传任意页数都能建完;
//   · 构建后读回: ≤4KB(小书)/0(大书, :1523 loadPageIndexCache), bail 有懒建降级不崩;
//   · 翻页+预取: ~4-8KB(一页正文两份 string, swap O(1) :1675; mini glyph 缓存
//     largest<6KB 强制回弹);
//   · 页码/书签/百分比跳转: ~1KB(驻留态) —— ensureIndexCapacity 仅 !indexOnSd_ 才走
//     (:2818), RAM 态 reserve 失败自动 convertIndexToSdResident() 转驻留兜底;
//   · 字号/边距/方向/编码切换(懒重建): 同款转驻留兜底(:868-869)。
//   30K 与 TXT 内部跳转闸 kJumpMinFreeHeap=32KB(TxtReaderActivity.cpp:2781)同量级:
//   低于它跳转走"释放 _prevFb + baseless 协作"分支 —— FLASH_SOFT_DU 下 _prevFb 本就
//   不存在(release 幂等 no-op), 无实际代价。
//   【手动调参】改下面这一个数字即可, 两个阈值都集中在本文件。
static constexpr size_t kReaderEntryHeapGateTxtBytes = 30u * 1024u;

// readerEntryHeapGateFor —— 按扩展名分派进书闸阈值。
// 【作用】返回该书格式应使用的进书闸字节数: TXT/Markdown 30KB, 其余(EPUB/PDF/XTC
//         /MOBI)60KB。
// 【入参】path —— 本书 SD 卡绝对路径(如 "/books/a.txt")。
// 【返回值】进书闸阈值(字节)。普通运行时函数(判定依赖 FsHelpers 字符串扫描, 无法
//         编译期求值), 代码进 flash/rodata, 无 DRAM 静态占用。
static size_t readerEntryHeapGateFor(const std::string& path) {
  // 作用: FsHelpers::hasTxtExtension/hasMarkdownExtension —— 扩展名判定。
  //   与 ReaderActivity::isTxtFile(:45-48)同款逻辑(.md 按 TXT 处理); isTxtFile 是
  //   private 静态成员(ReaderActivity.h:32), file-scope 函数不可访问, 故此处直调
  //   FsHelpers 同款判定。两处判定语义必须一致 —— 若 isTxtFile 增删扩展名, 这里同步。
  return (FsHelpers::hasTxtExtension(path) || FsHelpers::hasMarkdownExtension(path))
             ? kReaderEntryHeapGateTxtBytes
             : kReaderEntryHeapGateEpubBytes;
}

// bookTitleForGate —— 进书堆闸跳板页(EmptyActivity)的标题。
// 【作用】书名优先取最近阅读收录的元数据标题(用户在列表里看到的名字); 未收录(新书/
//        文件浏览器直开)退化为文件名主干(去目录、去扩展名)。
// 【入参】path —— 本书 SD 卡绝对路径(如 "/d11.epub")。
// 【返回值】std::string 标题(如 "三体" 或 "d11"; 保证非空 —— path 为空串时返回空串,
//           但闸门触发前已确保 initialBookPath 非空)。
static std::string bookTitleForGate(const std::string& path) {
  // 作用: RECENT_BOOKS.getDataFromBook(path) -> RecentBook —— 按路径查最近阅读记录
  //   (未收录返回 title 为空的记录), 收录过则用其元数据标题(与最近阅读列表显示一致)。
  const RecentBook rec = RECENT_BOOKS.getDataFromBook(path);
  if (!rec.title.empty()) return rec.title;
  // 文件名主干: 最后一个 '/' 之后、最后一个 '.' 之前("/d11.epub" -> "d11")。
  const size_t slash = path.find_last_of('/');
  const std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
  const size_t dot = name.find_last_of('.');
  return (dot == std::string::npos || dot == 0) ? name : name.substr(0, dot);
}

std::unique_ptr<Epub> ReaderActivity::loadEpub(const std::string& path, EpubLoadError* outError) {
  auto setErr = [&](EpubLoadError e) { if (outError) *outError = e; };
  if (!Storage.exists(path.c_str())) {
    LOG_ERR("READER", "File does not exist: %s", path.c_str());
    setErr(EpubLoadError::Permanent);  // 文件缺失: 重启无效
    return nullptr;
  }

  auto epub = makeUniqueNoThrow<Epub>(path, "/.aireader");
  if (!epub) {
    LOG_ERR("READER", "Failed to allocate EPUB object");
    setErr(EpubLoadError::OutOfMemory);  // new(nothrow) 失败 = 真 OOM, 重启堆全新或可成功
    return nullptr;
  }
  // First open: building the spine/TOC index (book.bin) takes a couple of seconds. Show the
  // indexing popup so it isn't a silent wait on the home screen. The cachePath/hash is known at
  // construction, so this check is valid before load(); a cached open loads in a blink -> no popup.
  // A rebuild is required when there is no cache at all OR the cache exists but
  // carries a stale version (e.g. 0x82 after a format bump). The old test only
  // checked file existence, so a stale cache was treated as "cached", skipping
  // both the indexing popup and the framebuffer loan -- and the rebuild then
  // failed because content.opf (often > 8 KiB for large books) needs the 32 KiB
  // inflate window that only the loaned framebuffer can supply on this device.
  const bool rebuildNeeded = !BookMetadataCache::isCacheCurrent(epub->getCachePath());
  if (rebuildNeeded) {
    // The popup replaces the restored Quick Resume frame, so the reader must clean it.
    allowFastInitialRefresh = false;
    GUI.drawPopup(renderer, tr(STR_INDEXING));
  }
  bool loaded;
  {
    // Lend the framebuffer's 48 KB to the container parse (expat + spine/TOC
    // build). The popup just displayed stays on the panel; whichever reader
    // activity follows redraws the full screen anyway. Required for ANY rebuild
    // (first open *and* stale-cache rebuild), not just a first open.
    std::optional<GfxRenderer::FrameBufferLoan> loan;
    if (rebuildNeeded) loan.emplace(renderer);
    loaded = epub->load(true);
  }
  if (loaded) {
    setErr(EpubLoadError::None);
    return epub;
  }

  LOG_ERR("READER", "Failed to load epub");
  // load() 返回 false = 结构性永久失败(非法 zip / 缺 content.opf / TOC 解析失败 / 元数据读取失败);
  // 真正的 OOM 在 -fno-exceptions 下会直接 abort()+硬重启(堆全新), 不会走到这里。故置 Permanent。
  setErr(EpubLoadError::Permanent);
  return nullptr;
}

std::unique_ptr<Epub> ReaderActivity::loadMobi(const std::string& path, EpubLoadError* outError) {
  auto setErr = [&](EpubLoadError e) { if (outError) *outError = e; };
  if (!Storage.exists(path.c_str())) {
    LOG_ERR("READER", "File does not exist: %s", path.c_str());
    setErr(EpubLoadError::Permanent);  // 文件缺失: 重启无效
    return nullptr;
  }

  // 1) 解析 MOBI -> 写重组临时 EPUB。
  Mobi mobi(path, "/.aireader");
  const std::string& epubPath = mobi.getTempEpubPath();

  // 1a) 若缓存的临时 EPUB 已存在但结构残缺(历史上某次生成中途崩溃/失败留下的半截文件),
  //     必须先删除, 否则后续永远读到坏文件(报 "File too small to be a valid zip")。
  if (Storage.exists(epubPath.c_str())) {
    ZipFile zf(epubPath);
    if (!zf.isValid()) {
      LOG_DBG("READER", "Stale/corrupt cached mobi epub detected, removing: %s", epubPath.c_str());
      Storage.remove(epubPath.c_str());
    }
  }

  // 1b) 不存在(或刚被清掉)则(重新)解析 MOBI 并写出临时 EPUB。
  if (!Storage.exists(epubPath.c_str())) {
    if (!mobi.load()) {
      LOG_ERR("READER", "Failed to parse MOBI: %s", path.c_str());
      setErr(EpubLoadError::Permanent);  // MOBI 解析失败(损坏/格式不支持): 重启无效
      return nullptr;
    }
  }

  // 2) 走与 EPUB 完全一致的分发/索引/加载链路(复用 EpubReaderActivity)。
  auto epub = makeUniqueNoThrow<Epub>(mobi.getTempEpubPath(), "/.aireader");
  if (!epub) {
    LOG_ERR("READER", "Failed to allocate EPUB object for MOBI");
    setErr(EpubLoadError::OutOfMemory);  // new(nothrow) 失败 = 真 OOM
    return nullptr;
  }
  // 首开需构建 spine/TOC 索引(book.bin), 显示索引弹窗; 缓存命中则瞬时加载。
  // 重建判定改为 isCacheCurrent(): 文件缺失 OR 版本旧(stale, 如 0x82)都算需要重建,
  // 否则旧版本缓存会被误判为"已缓存", 既跳过弹窗也跳过帧缓冲借出 -> 重建时
  // content.opf(大书常 >8KiB)要的 32KiB inflate 滑窗拿不到 -> 解析失败。
  const bool rebuildNeeded = !BookMetadataCache::isCacheCurrent(epub->getCachePath());
  if (rebuildNeeded) {
    // 弹窗会覆盖 Quick Resume 帧, 读者活动随后整屏重绘。
    allowFastInitialRefresh = false;
    GUI.drawPopup(renderer, tr(STR_INDEXING));
  }
  bool loaded;
  {
    // 借出帧缓冲 48KB 给容器解析(expat + spine/TOC 构建); 弹窗仍停在面板上。
    // 任何重建(首开 + stale 缓存重建)都需要, 不只首开。
    std::optional<GfxRenderer::FrameBufferLoan> loan;
    if (rebuildNeeded) loan.emplace(renderer);
    loaded = epub->load(true);
  }
  if (loaded) {
    setErr(EpubLoadError::None);
    return epub;
  }

  LOG_ERR("READER", "Failed to load mobi-backed epub");
  // load() 返回 false = 结构性永久失败(非法 zip / 缺 content.opf / 解析失败); 真 OOM 在 -fno-exceptions
  // 下会直接 abort()+硬重启, 不会走到这里。映射 epub 的失败分类。
  setErr(epub->lastLoadWasOutOfMemory() ? EpubLoadError::OutOfMemory
                                        : EpubLoadError::Permanent);
  // 自愈: Epub 加载失败(无论 epub 结构是否合法), 删除可能残缺/有缺陷的临时 EPUB,
  // 下次打开会重新解析 MOBI 生成, 避免坏缓存被永久复用。
  Storage.remove(epubPath.c_str());
  return nullptr;
}

std::unique_ptr<Xtc> ReaderActivity::loadXtc(const std::string& path) {
  if (!Storage.exists(path.c_str())) {
    LOG_ERR("READER", "File does not exist: %s", path.c_str());
    return nullptr;
  }

  auto xtc = makeUniqueNoThrow<Xtc>(path, "/.aireader");
  if (!xtc) {
    LOG_ERR("READER", "Failed to allocate XTC object");
    return nullptr;
  }
  if (xtc->load()) {
    return xtc;
  }

  LOG_ERR("READER", "Failed to load XTC");
  return nullptr;
}

std::unique_ptr<Txt> ReaderActivity::loadTxt(const std::string& path) {
  if (!Storage.exists(path.c_str())) {
    LOG_ERR("READER", "File does not exist: %s", path.c_str());
    return nullptr;
  }

  auto txt = makeUniqueNoThrow<Txt>(path, "/.aireader");
  if (!txt) {
    LOG_ERR("READER", "Failed to allocate TXT object");
    return nullptr;
  }
  if (txt->load()) {
    return txt;
  }

  LOG_ERR("READER", "Failed to load TXT");
  return nullptr;
}

std::unique_ptr<Pdf> ReaderActivity::loadPdf(const std::string& path) {
  if (!Storage.exists(path.c_str())) {
    LOG_ERR("READER", "File does not exist: %s", path.c_str());
    return nullptr;
  }

  auto pdf = makeUniqueNoThrow<Pdf>(path, "/.aireader");
  if (!pdf) {
    LOG_ERR("READER", "Failed to allocate PDF object");
    return nullptr;
  }
  // [2026-09-14 卡死修复] load() 前先释放差分基准帧 _prevFb(~52KB 连续 DRAM)。
  //   【根因链】不释放时 largest 常只 ~30-40KB: xref 表(每条 8B)要么翻倍扩容(峰值 新+旧+24KB
  //   守卫 ≈ 48KB+)、要么 reserveXref 按 /Size 一次开容量(4043 条=32KB+8KB 守卫)都掏不出 →
  //   xref 被截断在 ~3326 条 → 高编号对象(目录 root=4041、后段页树节点/图片)全部 miss →
  //   getObjByNum 的兜底 locateObjByScan 每个 miss 一次【全文件 21MB 扫描】且容量满时
  //   pushXrefForce 缓存失败 → 走页树要几十次全文件扫描 → loopTask 被同步阻塞数十分钟,
  //   看门狗被周期喂狗不复位 → 用户看到"设备完全卡死"(实测: 阿衰连载 21MB, 3326/4042)。
  //   释放 52KB 后 largest ≥ ~80KB, xref 一次开足 → 全部对象进表 → 不再触发任何全文件扫描。
  //   【恢复】与 PdfReaderActivity 路径 B 同机制: 下一次 displayBuffer 入口 ensure 自动重建
  //   _prevFb(全白); forceFullClearNext 先行武装, 首帧走 GC 全清, 不出差分残影。
  //   【代价】load 成功后的首帧多一次全刷黑闪(~870ms), PDF 打开本就全刷, 可接受。
  {
    const size_t freeBefore = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    const size_t largestBefore = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    display.releasePrevFrameBuffer();  // 幂等: _prevFb 为 null 时直接返回
    // forceFullClearNext 走全局 display(HalDisplay 同名方法): loadPdf 是 static 成员函数,
    // 拿不到 Activity 的 renderer 实例成员; display 是全局对象且与 renderer 共享同一底层
    // 帧缓冲/刷新状态, 效果等价(基准已丢弃, 下一次 displayBuffer 强制 GC 全清防残影)。
    display.forceFullClearNext();  // 基准已丢弃: 防差分残影(与 PdfReaderActivity 路径 B 同款)
    LOG_INF("READER", "released _prevFb before PDF load: free %u -> %u, largest %u -> %u bytes",
            static_cast<unsigned>(freeBefore),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
            static_cast<unsigned>(largestBefore),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
  }
  // PDF 的 load() 只解析 xref/页树, 不解码任何页面, 所以打开很快(数十毫秒级),
  // 不需要像 EPUB 那样弹"索引中"窗。
  if (pdf->load()) {
    return pdf;
  }

  LOG_ERR("READER", "Failed to load PDF: %s (%s)", path.c_str(),
          pdf->getLastError() ? pdf->getLastError() : "unknown");
  return nullptr;
}

void ReaderActivity::goToLibrary(const std::string& fromBookPath) {
  // If coming from a book, start in that book's folder; otherwise start from root
  auto initialPath = fromBookPath.empty() ? "/" : FsHelpers::extractFolderPath(fromBookPath);
  activityManager.goToFileBrowser(std::move(initialPath));
}

void ReaderActivity::onGoToEpubReader(std::unique_ptr<Epub> epub) {
  const auto epubPath = epub->getPath();
  currentBookPath = epubPath;
  ReadProgressReporter::setBookPath(currentBookPath);   // 记录当前书路径(供退出时取父文件夹名)
  ReadProgressReporter::startReadingTimer();            // 开始阅读计时
  activityManager.replaceActivity(
      std::make_unique<EpubReaderActivity>(renderer, mappedInput, std::move(epub), initialRefreshCountdown()));
}

void ReaderActivity::onGoToBmpViewer(const std::string& path) {
  activityManager.replaceActivity(std::make_unique<BmpViewerActivity>(renderer, mappedInput, path));
}

void ReaderActivity::onGoToImageViewer(const std::string& path) {
  // png/jpg/jpeg 云图片(及本地图片)走图片查看器: 内部用 CoverImage::decodeTo1bppFromFile 直写帧缓冲,
  // 打开后 Confirm 弹"设为关机壁纸"OptionPopup, Back 退出。
  activityManager.replaceActivity(std::make_unique<ImageViewerActivity>(renderer, mappedInput, path));
}

void ReaderActivity::onGoToXtcReader(std::unique_ptr<Xtc> xtc) {
  const auto xtcPath = xtc->getPath();
  currentBookPath = xtcPath;
  ReadProgressReporter::setBookPath(currentBookPath);
  ReadProgressReporter::startReadingTimer();
  activityManager.replaceActivity(
      std::make_unique<XtcReaderActivity>(renderer, mappedInput, std::move(xtc), initialRefreshCountdown()));
}

void ReaderActivity::onGoToTxtReader(std::unique_ptr<Txt> txt) {
  const auto txtPath = txt->getPath();
  currentBookPath = txtPath;
  ReadProgressReporter::setBookPath(currentBookPath);
  ReadProgressReporter::startReadingTimer();
  activityManager.replaceActivity(
      std::make_unique<TxtReaderActivity>(renderer, mappedInput, std::move(txt), initialRefreshCountdown()));
}

void ReaderActivity::onGoToPdfReader(std::unique_ptr<Pdf> pdf) {
  const auto pdfPath = pdf->getPath();
  currentBookPath = pdfPath;
  ReadProgressReporter::setBookPath(currentBookPath);
  ReadProgressReporter::startReadingTimer();
  activityManager.replaceActivity(
      std::make_unique<PdfReaderActivity>(renderer, mappedInput, std::move(pdf), initialRefreshCountdown()));
}

// ===== 打开 txt/epub 时按内容语言自动选用 SD 卡中日文字体 =====
// 探测一段 UTF-8 文本里的假名/汉字占比: 含假名→日文(NotoSansJP); 否则含足量汉字→简体中文(NotoSansSC)。
// 返回应使用的 SD 字体家族名, 非 CJK 文本返回 nullptr(不覆盖当前设置)。
static const char* detectCjkFontFamily(std::string_view sample) {
  const unsigned char* p = reinterpret_cast<const unsigned char*>(sample.data());
  const unsigned char* end = p + sample.size();
  size_t kana = 0, han = 0;
  while (p < end) {
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;                                   // 字符串结束(utf8NextCodepoint 遇 '\0' 返回 0)
    // 边界安全性: 两个调用方的缓冲都保证尾随 '\0'(TXT: vector 零初始化 + 尾部留 1 字节;
    // EPUB: readItemContentsToBytes trailingNullByte=true), 截断在采样末尾的多字节序列
    // 最多读到那个 '\0' 即停, 不会越过缓冲。
    if (cp >= 0x3040 && cp <= 0x30FF) kana++;             // 平假名 + 片假名 → 日文强特征
    else if (cp >= 0x4E00 && cp <= 0x9FFF) han++;         // CJK 统一表意文字(汉字)
  }
  if (kana > 0) return "NotoSansJP";                      // 日文书必含假名
  if (han >= 4) return "NotoSansSC";                     // 足量汉字 → 简体中文(阈值避偶发误判)
  return nullptr;                                        // 拉丁/其它: 不强制切换字体
}

// [2026-11-23 用户拍板] 自动检测不得覆盖用户显式激活的字体 —— 先探测当前激活字体能否渲染
//   本书语言所需码点(假名/汉字), 能渲染 → 不切换(用户选的霞鹜文楷/思源宋直接读日文书中文书);
//   探测不到已加载字体(返回 id=0, 如空闲卸载后未重载)或缺字 → 才切到自动家族(旧行为)。
// 若 SD 卡上确实存在该家族且当前字体缺字才切换并重新加载; 否则不动(避免覆盖用户选择)。
static void applyAutoSdCjkFont(GfxRenderer& renderer, const char* family) {
  if (!family) return;
  if (!sdFontSystem.registry().findFamily(family)) return;   // 卡上没有该字体 → 跳过
  // 本书语言所需的代表性码点: family 由 detectCjkFontFamily/dc:language 推出, 与探测码点一一对应
  // (NotoSansJP ← 含假名 → 探测假名; NotoSansSC ← 汉文 → 探测汉字)。
  const uint32_t probeCp = (strcmp(family, "NotoSansJP") == 0) ? 0x3042  /* あ */
                                                              : 0x4E00; /* 一 */
  // 当前激活 SD 字体的渲染字体 ID: 未加载(空闲卸载且未重载)时 resolveFontId 返回 0,
  // fontHasCodepoint(0,..) 安全返回 false → 落到下方切换(与旧行为一致)。
  int curFontId = 0;
  if (SETTINGS.sdFontFamilyName[0] != '\0' && SETTINGS.sdFontIdResolver != nullptr) {
    curFontId = SETTINGS.sdFontIdResolver(SETTINGS.sdFontResolverCtx, SETTINGS.sdFontFamilyName,
                                          SETTINGS.fontPointSize);
  }
  if (curFontId != 0 && renderer.fontHasCodepoint(curFontId, probeCp)) {
    LOG_DBG("READER", "auto CJK font skipped: current '%s' covers U+%04lX", SETTINGS.sdFontFamilyName,
            static_cast<unsigned long>(probeCp));
    return;  // 用户字体已能渲染本书语言 → 尊重用户选择, 不覆盖
  }
  strncpy(SETTINGS.sdFontFamilyName, family, sizeof(SETTINGS.sdFontFamilyName) - 1);
  SETTINGS.sdFontFamilyName[sizeof(SETTINGS.sdFontFamilyName) - 1] = '\0';
  // [2026-11-23] 名字换成自动家族后, 原地激活记录的路径不再与之配对, 必须一并清掉:
  //   否则下次开机若受管同名家族已被删, 注入会拿残留路径生成一个叫旧名字、内容却是
  //   另一份文件的"错配虚拟家族"。自动选择不落盘(重启后恢复用户显式选择, 旧行为如此)。
  SETTINGS.sdFontFamilyPath[0] = '\0';
  sdFontSystem.ensureLoaded(renderer);                      // 重新加载检测到的家族
}

// txt: 读前 8KB 采样(缓冲多留 1 字节作 UTF-8 终止符, 防边界多字节越界)。
//   [2026-10-27 OOM 防崩] 本函数曾导致打开大书 abort(): 读成功后 std::string sample(buf) 会再分配
//   ~8KB, 堆碎片化 largest<8KB 时 operator new 抛 std::bad_alloc → 无人 catch → terminate → abort
//   (崩溃 backtrace 定位到本文件旧 335 行)。修复: ① 进函数先查 largest ≥ 8KB+4KB 余量, 不够就跳过
//   字体自动检测(非关键路径, 失败只是不自动切字体); ② 采样改传 string_view 零拷贝, 全函数不再有
//   任何可能抛异常的堆分配。
static void autoFontForTxt(GfxRenderer& renderer, const Txt& txt) {
  constexpr size_t kSampleLen = 8192;
  // 作用: heap_caps_get_largest_free_block —— 返回内部堆最大连续可分配块字节数; 低于采样缓冲
  //   需求(8193B + 4KB 余量)说明堆已碎片化, 直接放弃本次字体检测, 不冒 bad_alloc 风险。
  if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < kSampleLen + 1 + 4096) {
    LOG_DBG("READER", "skip TXT font detect: heap largest block < 8KB+margin");
    return;
  }
  std::vector<uint8_t> buf(kSampleLen + 1);              // 末尾留 0 终止符
  if (!txt.readContent(buf.data(), 0, kSampleLen)) return;
  // string_view 零拷贝: 不再为采样构造 std::string(那一步的 ~8KB new 曾在低堆下抛 bad_alloc 致命)。
  applyAutoSdCjkFont(renderer,
                     detectCjkFontFamily(std::string_view(reinterpret_cast<const char*>(buf.data()))));
}

// epub/mobi: 优先用元数据 dc:language(zh/ja); 缺失则采样首章 XHTML 文本。
static void autoFontForEpub(GfxRenderer& renderer, const Epub& epub) {
  const char* family = nullptr;
  const std::string& lang = epub.getLanguage();          // 例: "zh" / "ja" / "en" / "zh-CN"
  if (lang.rfind("ja", 0) == 0) family = "NotoSansJP";
  else if (lang.rfind("zh", 0) == 0) family = "NotoSansSC";
  if (!family && epub.getSpineItemsCount() > 0) {
    const auto item = epub.getSpineItem(0);             // SpineEntry.href 为首章路径
    size_t sz = 0;
    // readItemContentsToBytes 用 malloc 分配, 末尾 trailingNullByte=true; 用后须 free()(见 Epub.cpp 用法)
    uint8_t* data = epub.readItemContentsToBytes(item.href, &sz, true);
    if (data && sz > 0) {
      // string_view 零拷贝: 章节采样可达数十 KB, 不再为它构造 std::string(低堆下该 new 可能抛
      // bad_alloc 致命, 与 autoFontForTxt 同型风险)。
      family = detectCjkFontFamily(std::string_view(reinterpret_cast<const char*>(data), sz));
    }
    if (data) free(data);
  }
  applyAutoSdCjkFont(renderer, family);
}

void ReaderActivity::onEnter() {
  Activity::onEnter();

  if (initialBookPath.empty()) {
    goToLibrary();  // Start from root when entering via Browse
    return;
  }

#ifdef FLASH_SOFT_DU
  // =====================================================================
  //  [2026-11-11 进书堆闸·用户指令] largest < 阈值(TXT 30KB)→ EmptyActivity 跳板 +
  //  静默启动重开本书
  //  [2026-11-30 用户指令·EPUB 开书必重启] 非 TXT 格式(EPUB/PDF/XTC/MOBI)【每次开书】
  //  都走跳板+静默重启, 不再看 largest(详见下方 gateTriggered 注释)。
  //  【背景】FLASH_SOFT_DU 下 EPUB 整会话 baseless(_prevFb 退休), DEFLATED 图片惰性提取的
  //        InflateStream::init(true) ~43KB 连续块必须从堆上拿(详见 kReaderEntryHeapGateEpubBytes
  //        注释); TXT 无该硬块, 索引全链路已结构性消除大块需求(详见 kReaderEntryHeapGateTxtBytes
  //        注释), 故按扩展名分派。堆碎片跨会话累积(退出不再静默重启)后, largest 跌破该线
  //        → 图片整本失效(41.9KB 实证) → 开书前一次性静默重启整理堆, 给本书全新堆。
  //        实测补充: 开书时过闸 ≠ 全场健康 —— 会话中段 SCT 整章重建/advance 填表把
  //        largest 从 30.9KB 切到 14.9KB 且不恢复, 故 EPUB 改为无条件重启。
  //  【时序】此处写 reopenType 11/12/13(= readerReopenType()+4, 还原来源界面) + 本书路径 →
  //        replaceActivity(EmptyActivity(书名)): 跳板页上屏显示书名 → onEnter 首帧推屏完成后
  //        clearNavigationRecord + silentRestart(true) → 重启后 main.cpp 11/12/13 路由
  //        (ensureSdReadyForReopen 补挂 SD + txtBuildRestart 预算防循环 + 还原 readerOrigin_)
  //        goToReader 重开本书, 堆全新 → 图片提取可靠。
  //  【范围】仅书籍格式(epub/mobi/txt/xtc): 图片/BMP 查看器有自己的内存机制, 不经此闸。
  //        放 ensureLoaded 之前: 字体加载(~12KB)会改变 largest 口径, 闸门以"进书前"裸堆为准。
  //  【onExit 安全性】replaceActivity 为 defer 语义(pendingActivity, ActivityManager.cpp:244),
  //        本 onEnter 返回后 loop 下一轮 Replace 才销毁本活动 → 各 reader 的 onExit 跑的是
  //        "书未开"路径(epub/txt/pdf/xtc 均 null), 全部 null 安全; unloadForIdle 对未加载字族
  //        no-op(闸门在 ensureLoaded 之前, 字体尚未加载)。
  // =====================================================================
  if (!isBmpFile(initialBookPath) && !isImageFile(initialBookPath)) {
    // 作用: readerEntryHeapGateFor(path) —— 按扩展名取本书格式的闸门阈值(TXT 30KB/其余 60KB)。
    const size_t gateBytes = readerEntryHeapGateFor(initialBookPath);
    const bool isTxtBook = (gateBytes == kReaderEntryHeapGateTxtBytes);
    const size_t largestNow = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    // [2026-11-30 用户指令·EPUB 开书必重启] 非 TXT 格式(EPUB/PDF/XTC/MOBI)【每次开书都】
    //   走跳板+静默重启, 去掉原 "largest≥60KB 直接打开" 的判断。理由: 堆碎片即使开书时
    //   过了闸, 会话中段仍会被 SCT 整章重建 / advance 填表 / 图片惰性提取逐步切碎
    //   (2026-11-30 实测: 开书时 30.9KB → 中段 largest 掉到 14.9KB 且不恢复) —— 开书这一
    //   刻一次性重启给全新堆, 是唯一能保证"整场阅读都在健康堆布局上跑"的手段。
    //   【防循环】静默重启回来的重开(main.cpp 11/12/13 路由与 OOM 回阅读器路由)带
    //   fromEntryRestart=true → readerEntryRestarted()=true → 直接跳过本闸, 保证
    //   "开一次书只重启一次"; 重开后堆全新, TXT 的 30KB 判断也必然通过, 行为等价。
    //   TXT(含 Markdown)保持原判断不变: largest < 30KB 才跳板重启(无 EPUB 的 43KB
    //   inflate 硬块, 无必重启的理由)。
    const bool gateTriggered = activityManager.readerEntryRestarted()
                                   ? false
                                   : (isTxtBook ? (largestNow < gateBytes) : true);
    if (gateTriggered) {
      LOG_INF("READER", "Entry heap gate: %s (largest=%u, txtGate=%uB) -> trampoline + silent restart to reopen %s",
              isTxtBook ? "TXT largest below gate" : "EPUB always-restart (2026-11-30 user directive)",
              (unsigned)largestNow, (unsigned)gateBytes, initialBookPath.c_str());
      // 跳板页书名渲染需要 SD 全字库: 书名是动态内容, flash 烘焙候选①只覆盖 UI 文案用字
      // (~778 汉字), 未加载 SD 字体时书名里的库外字会显示方块。此处 ensureLoaded(反正马上
      // 重启, 分配的 ~12KB 字体元数据随堆清零); SD 读失败则退化为 flash 覆盖, 无碍跳板语义。
      sdFontSystem.ensureLoaded(renderer);
      // 作用: ActivityManager::readerReopenType() + 4 —— 与 silentRestartToReopenEpub 同款映射:
      //   7(文件浏览器)/8(最近阅读)/9(其它) -> 11/12/13("重开本书"), 重启后还原来源界面。
      const uint8_t reopenType =
          static_cast<uint8_t>(activityManager.readerReopenType() + 4);
      // 作用: NvsStore::instance().setReopenFile(type, path) —— 写续开记录(重启后 11/12/13 路由按它重开)。
      NvsStore::instance().setReopenFile(reopenType, initialBookPath);
      // 作用: ActivityManager::replaceActivity —— defer 语义(pendingActivity), 下一轮 Replace
      //   分支销毁本活动并进入 EmptyActivity; 在 onEnter 内调用安全(见上方 onExit 安全性注释)。
      activityManager.replaceActivity(
          std::make_unique<EmptyActivity>(renderer, mappedInput, bookTitleForGate(initialBookPath)));
      return;  // 本活动让位: EmptyActivity onEnter 上屏后静默重启, 本函数不再参与开书
    }  // end: gateTriggered(触发跳板)
  }  // end: 仅书籍格式经闸(图片/BMP 不经此闸)
#endif  // FLASH_SOFT_DU

  sdFontSystem.ensureLoaded(renderer);

  currentBookPath = initialBookPath;

  // [2026-10-27 fix A] EPUB/MOBI 开书失败的统一收尾: 区分"永久失败"与"瞬时 OOM"。
  //   - Permanent(文件损坏/缺失/解析失败): 重启无效, 报错后退回上一界面, 不再进入重启循环
  //     (此前坏书会连重启 TXT_BUILD_RESTART_MAX=3 次才回主页, 见 2026-10-27 第一起崩溃)。
  //   - OutOfMemory(瞬时, new(nothrow) 分配失败): 重启后堆全新, 重开有机会成功 → 保留静默重启重开本书。
  //   (注: 真正的 OOM 在 -fno-exceptions 下会直接 abort()+硬重启, 不经此路径; 此处 OutOfMemory 仅对应
  //    makeUniqueNoThrow 的 nothrow 分配失败这一类。)
  auto handleEpubOpenFailure = [&](const std::string& path, EpubLoadError err) {
    if (err == EpubLoadError::OutOfMemory) {
      LOG_ERR("READER", "EPUB open OOM -> silent restart to reopen book");
      silentRestartToReopenEpub(renderer, path);
      return;  // ESP.restart() 硬复位, 防御性收尾(重启后不返回)
    }
    LOG_ERR("READER", "EPUB open permanent failure -> show error and go back");
    GUI.drawPopup(renderer, tr(STR_EPUB_OPEN_FAILED));
    delay(1500);  // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再退回, 保证错误提示真实上屏可见
    onGoBack();
  };

  if (isBmpFile(initialBookPath)) {
    onGoToBmpViewer(initialBookPath);
  } else if (isImageFile(initialBookPath)) {
    // png/jpg/jpeg: 用图片查看器打开(此前误走 ePub 加载器, 因缺扩展名分支而解析失败, 见 lib/Epub/Epub.cpp:358)。
    onGoToImageViewer(initialBookPath);
  } else if (isXtcFile(initialBookPath)) {
    auto xtc = loadXtc(initialBookPath);
    if (!xtc) {
      onGoBack();
      return;
    }
    onGoToXtcReader(std::move(xtc));
  } else if (isTxtFile(initialBookPath)) {
    auto txt = loadTxt(initialBookPath);
    if (!txt) {
      onGoBack();
      return;
    }
    autoFontForTxt(renderer, *txt);   // 自动识别语言并加载对应 SD 字体(中文/日文)
    onGoToTxtReader(std::move(txt));
  } else if (isMobiFile(initialBookPath)) {
    // 旧版 MOBI: 解 MOBI 重组临时 EPUB 后, 走与 EPUB 相同的 EpubReaderActivity。
    EpubLoadError mobiErr = EpubLoadError::None;
    auto epub = loadMobi(initialBookPath, &mobiErr);
    if (!epub) {
      // [2026-10-27 fix A] 区分永久失败(文件损坏)与瞬时 OOM: 前者报错退回(不重启循环),
      //   后者保留静默重启重开本书(堆全新或可成功)。详见 handleEpubOpenFailure。
      handleEpubOpenFailure(initialBookPath, mobiErr);
      return;
    }
    autoFontForEpub(renderer, *epub);   // 自动识别语言并加载对应 SD 字体(中文/日文)
    onGoToEpubReader(std::move(epub));
  } else if (isPdfFile(initialBookPath)) {
    // ⚠️ 必须排在最后的 `else`(EPUB 兜底)【之前】:
    //    那个兜底会把一切未知扩展名送进 Epub 加载器, PDF 进去会被判为非法 zip 而打不开。
    auto pdf = loadPdf(initialBookPath);
    if (!pdf) {
      onGoBack();
      return;
    }
    onGoToPdfReader(std::move(pdf));
  } else {
    EpubLoadError epubErr = EpubLoadError::None;
    auto epub = loadEpub(initialBookPath, &epubErr);
    if (!epub) {
      // [2026-10-27 fix A] 区分永久失败(文件损坏/缺失/解析失败)与瞬时 OOM: 前者报错退回
      //   (不重启循环), 后者保留静默重启重开本书。详见 handleEpubOpenFailure。
      handleEpubOpenFailure(initialBookPath, epubErr);
      return;
    }
    autoFontForEpub(renderer, *epub);   // 自动识别语言并加载对应 SD 字体(中文/日文)
    onGoToEpubReader(std::move(epub));
  }
}

void ReaderActivity::onGoBack() { finish(); }
