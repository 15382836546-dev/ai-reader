// PdfReaderActivity.cpp —— PDF 阅读器实现
//
// 本文件引入的头文件及其提供的【宏 / 类型 / 函数】:
//   "PdfReaderActivity.h" —— 本 Activity 声明(pdf/currentPage/pagesUntilFullRefresh 等成员)
//   <GfxRenderer.h>       —— GfxRenderer(drawCenteredText/clearScreen/getScreenWidth/getWriteTarget/displayBuffer)
//   <HalDisplay.h>        —— 全局 display(releasePrevFrameBuffer/ensurePrevFrameBuffer/forceFullClearNext)
//   <HalStorage.h>        —— 全局 Storage(exists/openFileForRead)、HalFile(read/close)
//   <I18n.h>              —— tr()、STR_* 文案 id
//   <Logging.h>           —— LOG_ERR / LOG_INF / LOG_DBG
//   <Memory.h>            —— makeUniqueNoThrow(-fno-exceptions 下 new 会 abort)
//   <esp_heap_caps.h>     —— heap_caps_get_free_size / heap_caps_get_largest_free_block
//                            (空白页 ERR 日志附带堆实况, 区分"堆不够"与"图本来就不支持")
//   "CrossPointSettings.h" —— 全局 SETTINGS(statusBarSpec/longPressButtonBehavior/getRefreshFrequency)
//   "CrossPointState.h"   —— 全局 APP_STATE(openEpubPath/saveToFile/readerActivityLoadCount)
//   "MappedInputManager.h" —— MappedInputManager(Button::Confirm 等按键查询)
//   "ProgressFile.h"      —— ProgressFile::writeAtomic(原子写阅读进度)
//   "ReaderUtils.h"       —— detectPageTurn/detectTouchPageTurn/handleBackNavigation/displayWithRefreshCycle
//   "RecentBooksStore.h"  —— 全局 RECENT_BOOKS(addBook/setProgress)
//   "SdCardFontSystem.h"  —— 全局 sdFontSystem + unloadForIdle(renderer): [2026-11-11 空闲全卸载]
//                            onExit 把 SD 字体全部驻留(区间表/kern/advance/字形缓存/句柄)归还堆,
//                            重载由进书 ensureLoaded 与界面 CJK miss 钩子按需完成
//   "activities/ActivityManager.h" —— activityManager.goToReader/goToFileBrowser
//   "network/ReadProgressReporter.h" —— ReadProgressReporter::stopAndReportReadingProgress(阅读退出上报时长/进度, 5 周期节流)
//   "components/UITheme.h" —— 全局 GUI(drawStatusBar)
//   "activities/ActivityResult.h" —— MenuResult / PageResult / ActivityResult / std::get
//   "fontIds.h"           —— NOTOSANS_12/14/16/18_FONT_ID、UI_12_FONT_ID(点阵字体 id)
//   <variant>             —— std::holds_alternative: PdfReaderMenuActivity 回传 PageResult/MenuResult 区分
//   <Arduino.h>           —— millis(): [2026-09-09] 给整页解析耗时打点, 用于实测"不读缓存、每页
//                            直接解析"的速度, 评估 SD 页缓存到底值不值得保留
//
// 【内存纪律】本项目无 PSRAM, DRAM 约 300KB:
//   · 本文件不申请任何大块堆内存; 整页解码由 lib/Pdf 流式完成(见 lib/Pdf/Pdf.cpp);
//   · 页缓存是 SD 上的 1bpp BMP(约 55KB/页), 不占 DRAM。

#include "PdfReaderActivity.h"

#include <Arduino.h>  // millis(): 整页解析耗时打点(见 PDFR_PAGE_CACHE_ENABLED 注释)

#include <GfxRenderer.h>
#include <HalDisplay.h>  // 全局 display: releasePrevFrameBuffer()/forceFullClearNext()(页解码前腾 52KB)
#include <HalStorage.h>
#include <I18n.h>
#include <FsHelpers.h>        // FsHelpers::extractFolderPath(): getScreenshotInfo() 取图书父目录, 截图落本书目录
#include <Logging.h>
#include <Memory.h>
#include <esp_heap_caps.h>  // heap_caps_get_free_size/get_largest_free_block: 空白页 ERR 日志带堆实况
#include <variant>          // std::holds_alternative/std::get: PdfReaderMenuActivity 回传 PageResult/MenuResult 区分

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "MappedInputManager.h"
#include "ProgressFile.h"
#include "ReaderUtils.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"  // [2026-11-11 空闲全卸载] onExit 调 sdFontSystem.unloadForIdle(renderer)
#include "activities/ActivityManager.h"
#include "components/UITheme.h"
#include "activities/ActivityResult.h"            // MenuResult / PageResult / ActivityResult / std::get
#include "fontIds.h"
#include "I18nKeys.h"
#include "NvsStore.h"        // NvsStore::instance().setReopenFile(7, path): 低堆退出重启前写 type=7, 供重启后回文件浏览器
#include "network/ReadProgressReporter.h"  // ReadProgressReporter: shouldReportReadingProgress(peek)/stopAndReportReadingProgressBlocking(阻塞上报)/consumeReadSlotIfActive(推进计数), 5 周期节流
#include "SilentRestart.h"   // silentRestart(): 低堆恢复失败兜底(软重启整理堆碎片, 跳过启动屏直进主页)
#include "util/TaskWatchdog.h"  // resetTaskWatchdogIfSubscribed(): 整页解析期间喂 TWDT, 防看门狗重启

// 日志标签(与其它阅读器一致的 3 字符风格)。
static constexpr const char* kTag = "PDFR";

// =====================================================================
// [2026-09-09 临时开关] SD 页缓存总闸
// =====================================================================
// 0 = 停用页缓存: 每次翻页都【直接解析 PDF】渲染, 既不读也不写 /.aireader/pdf_<hash>/page_N.bmp。
// 1 = 恢复原行为: 路径 A(命中缓存 → memcpy 铺屏)优先, 路径 B 解码后落盘。
//
// 【为什么停用时要连"写入"一起关】只关读取的话, 每页仍会多一次 55KB 的 SD 写入:
//   ① 拖慢本就偏慢的路径 B(SD 写比读更慢); ② 白写 —— 反正没人读; ③ 白白磨损 SD。
//   故这里做成总闸, 读写同开同关。
//
// 【评估方法】刷入后翻页, 看日志里两条:
//   [PDFR] page N decoded in X ms        —— 纯解析耗时(不含推屏)
//   [GFX ] Time = Y ms from clearScreen to displayBuffer  —— 解析 + 绘制 + 推屏总耗时
//   与启用缓存时的 84 ms(命中 memcpy)/193~201 ms(路径 B)对比即可判断。
// 【注意】路径 B 目前强制 releasePrevFrameBuffer() + forceFullClearNext(),
//   即每页都是 GC 全刷(~884ms 刷新耗时), 停用缓存后【每一页】都走这个全刷,
//   而命中缓存时走的是 displayWithRefreshCycle(多为 DU ~406ms)。这是停用缓存最大的代价,
//   实测时请一并看 [REFRESH] panel=... mode= 那一行。
#define PDFR_PAGE_CACHE_ENABLED 1  // 必须是宏: 预处理器 #if 认不出 constexpr 常量

namespace {
// 【作用】统计 1bpp 帧缓冲里"有墨"的字节数(非 0xFF 的字节), 用于判断"这一页到底画出东西没有"。
//   【为什么按字节而不是按像素】1bpp 下 0xFF 表示该字节覆盖的 8 个像素全白; 逐字节比逐像素快
//   8 倍且无需移位。这里只关心"整页是否全白", 不需要精确像素数, 故字节级足够。
// 【入参】fb —— 帧缓冲首址(可为 nullptr, 此时返回 0); w/h —— 画布宽高(像素)。
// 【返回值】uint32_t —— 非 0xFF 的字节数; 0 == 整页全白(一个点都没画)。
uint32_t countInkBytes(const uint8_t* fb, int w, int h) {
  if (fb == nullptr || w <= 0 || h <= 0) {
    return 0;
  }
  const size_t rowBytes = static_cast<size_t>(w) / 8u;  // 1bpp: 每屏行的字节数
  if (rowBytes == 0) {
    return 0;
  }
  uint32_t ink = 0;
  for (int y = 0; y < h; ++y) {
    const uint8_t* row = fb + static_cast<size_t>(y) * rowBytes;
    for (size_t i = 0; i < rowBytes; ++i) {
      if (row[i] != 0xFF) ++ink;
    }
  }
  return ink;
}
}  // namespace

int PdfReaderActivity::pickFont(float sizePx, bool bold) {
  (void)bold;  // 点阵字体没有粗体变体, 粗体信息暂时用不上
  // 项目只有 12/14/16/18 四档正文字号, 取"最接近且不小于"的那一档。
  //   【为什么不往小取】PDF 正文常在 9~11pt, 缩到屏上可能只有 10~13px; 若取更小档会糊成一团,
  //   取 12 是"能看清"的下限。超大字号(标题)一律封顶到 18, 避免标题撑爆行。
  if (sizePx < 13.0f) {
    return NOTOSANS_12_FONT_ID;
  }
  if (sizePx < 15.0f) {
    return NOTOSANS_14_FONT_ID;
  }
  if (sizePx < 17.0f) {
    return NOTOSANS_16_FONT_ID;
  }
  return NOTOSANS_18_FONT_ID;
}

void PdfReaderActivity::onEnter() {
  Activity::onEnter();

  if (!pdf) {
    return;
  }

  // 作用: setupCacheDir() —— 确保 /.aireader/pdf_<hash>/ 存在, 否则后面写页缓存会失败。
  pdf->setupCacheDir();

  loadProgress();

  // [2026-09-11] 累计阅读时长: 载入本书已存秒数, 记录本次会话起点(退出时累加落盘)
  readingSecondsTotal_ = loadReadingSeconds();
  sessionStartMs_ = millis();

  // [2026-11-21 自动翻页开机恢复] 与 EPUB/TXT 同范式: 进书时按 NVS 持久值恢复自动翻页
  //   (SETTINGS.readerAutoTurnOption, 单位秒, 0=关)。此前 autoTurnOption_ 仅在阅读菜单
  //   返回路径被赋值(:680), 首次进书恒为 0 —— 必须开一次菜单再返回才激活自动翻页。
  //   消费点在 render 的 autoTurnIntervalMs(:727-729, 0/越界即不翻页), 直接赋值即可。
  autoTurnOption_ = SETTINGS.readerAutoTurnOption;

  // [2026-09-10] 打开 PDF 后立刻扫一次第 1 页 XObject, 检测 progressive JPEG 数量(固件不支持)。
  //   漫画 PDF 几乎所有页都引用同一张图, 扫一页足够代表全书; 若 > 0 就在 render() 弹"格式不支持"全屏提示。
  //   复用 jpegPool_ 流式检测 SOF marker, 不渲染任何像素, 约 5ms 完成, 用户无感。
  progressiveImageCount_ = pdf->scanAndCountProgressiveImages();
  if (progressiveImageCount_ > 0) {
    LOG_ERR(kTag, "PDF contains %d progressive JPEG image(s) — reader will show 'unsupported format' prompt",
            progressiveImageCount_);
    unsupportedFormatShown_ = true;
  }

  // 与 Xtc/Epub 同约定: 记录"最后打开的书"并进入最近阅读列表。
  APP_STATE.openEpubPath = pdf->getPath();
  APP_STATE.saveToFile();
  RECENT_BOOKS.addBook(pdf->getPath(), pdf->getTitle(), pdf->getAuthor(), pdf->getThumbBmpPath());

  requestUpdate();
}

void PdfReaderActivity::onExit() {
  // [2026-09-04 静默重启恢复"上一界面"] 退出前: 先保存会话状态, 再尝试恢复差分基准帧缓冲 _prevFb
  //   (阅读期曾为 PDF xref 连续 RAM 释放, 见 ReaderActivity::loadPdf 的 releasePrevFrameBuffer)。
  //   若 ensure 失败(堆已碎片化) → 软重启整理堆碎片前, 先把"当前 PDF 的 SD 卡绝对路径"写入 NVS 续开记录
  //   (type=7 + 路径), 复用 main.cpp 的 reopenType==7 分支: 重启后 goToFileBrowser(reopenPath) 打开文件浏览器
  //   (从最近阅读(RecentBooks)打开则写 type=8, 重启后 goToRecentBooks 回最近阅读界面, 见 2026-09-23 改动)
  //   并定位到本 PDF 所在目录(且选中本 PDF), 即"回到打开 PDF 之前的那个界面 + 恢复其目录结构",
  //   而非重开 PDF 本身 / 回主页(用户 09-04 明确要求, 与 ImageViewerActivity::onExit 的 type=6 兜底完全同构)。
  const std::string exitPath = pdf ? pdf->getPath() : "";

  // [2026-09-24] 接入阅读进度上报(百分比, 与 EPUB 同约定: pages=全书进度%[0,100], totalPage=100)。
  //   须在 pdf.reset() 之前取标题/页数(重置后悬空); calculateProgress 返回 1..100 整数百分比(全书进度, 见 XtcReaderActivity:464)。
  std::string bookTitle = pdf ? pdf->getTitle() : "";
  int pdfPages = 0;
  if (pdf) {
    const uint32_t pageCount = pdf->getPageCount();
    // 末页哨兵(currentPage == pageCount)钳回末页之前, 避免算越界进度(同 saveProgress:538 / getReaderInfo:565)。
    const uint32_t clampedPage = (pageCount > 0 && currentPage >= pageCount) ? pageCount - 1 : currentPage;
    const int pdfProgressPercent = (pageCount > 0)
        ? static_cast<int>(pdf->calculateProgress(clampedPage))   // 已为 1..100 整数百分比, 不可再 ×100(否则任何页都变成 100%)
        : 0;
    pdfPages = (pdfProgressPercent < 0) ? 0 : (pdfProgressPercent > 100 ? 100 : pdfProgressPercent);
  }

  Activity::onExit();

  // [2026-09-11] 累计阅读时长: 本会话时长累加后落盘(必须在 pdf.reset() 之前, 否则取不到缓存目录)
  {
    const uint32_t sessionSec = (millis() - sessionStartMs_) / 1000;
    saveReadingSeconds(readingSecondsTotal_ + sessionSec);
  }

  APP_STATE.readerActivityLoadCount = 0;
  APP_STATE.saveToFile();
  pdf.reset();

  // [2026-11-11 空闲全卸载] 与 EPUB/TXT 同约定: 退出阅读器后不保留任何 SD 字体驻留
  //   (字形缓存/advance 表/区间表/kern 类表/.cpfont 句柄全释放), largest 回弹到进书前
  //   水平。unloadForIdle 内部先落盘 advance 表再整体卸载 + 强制收割墓碑(此处仍持
  //   RenderLock, 零 UAF); 无 SD 字族时 no-op(保住 flash fallback)。重载: 进书
  //   ensureLoaded / 界面动态中文 CJK miss 钩子; 固定中文 UI 文案走 flash 字体, 下方
  //   toast 不受影响。置于上报分支之前 → TLS 握手多得 ~15-20KB 堆; :231
  //   ensurePrevFrameBuffer(52KB) 的成功率因 largest 变大而提高。
  sdFontSystem.unloadForIdle(renderer);

  // [2026-09-24] 参考 EPUB/TXT OOM 安全上报路径: 退出时若需要上报(setBookProgress 周期内首次 + 云端书),
  //   此刻堆仍被阅读会话 + ~52KB _prevFb 占满, TLS 握手会 OOM(日志实证 TXT: free 跌到 3KB / esp_wifi_init ESP_ERR_NO_MEM)。
  //   故释放内存 + 释放 _prevFb 后阻塞上报, 再静默重启; 重启后由 type=7/8 路由回文件浏览器 / 最近阅读界面(与 EPUB 一致,
  //   而非重开 PDF 本身——用户要求退出后回到"打开 PDF 之前的界面")。
  if (ReadProgressReporter::shouldReportReadingProgress(pdfPages, 100)) {
    // 软重启全程 ~2s 且屏幕保留旧画面, 先明示"正在保存状态"避免用户以为按键无响应/死机。
    GUI.drawPopup(renderer, tr(STR_SAVING_STATUS));  // 自行刷屏, 叠加"正在保存状态"提示框
    delay(500);                                // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s), 保证 toast 真实上屏

    // 作用: display.releasePrevFrameBuffer() —— 释放 ~52KB 差分基准帧缓冲(幂等, 内部 _prevFb 为 null 时直接返回)。
    //   上方已释放阅读会话内存, 但 _prevFb 仍占 ~52KB 连续 DRAM, 是 wolfSSL 握手 OOM 的根因; 释放后
    //   free/largest 回弹, 握手不易 OOM。时序安全: toast 已物理上屏且此后不再刷新屏幕, 释放不影响已显示内容。
    display.releasePrevFrameBuffer();           // 释放 52KB, 给上报腾堆

    ReadProgressReporter::stopAndReportReadingProgressBlocking(pdfPages, 100, bookTitle);  // 阻塞等结果(成功/失败均返回)

    // [2026-09-24] 记住"上一级界面": 从最近阅读打开→type=8 回最近阅读; 从文件浏览器打开→type=7 回文件浏览器;
    //   其它入口(Home 继续阅读挂件 / PhonePush / Web / KOReader 同步)→type=9 回主页(而非错误地跳 sdcard)。reopenType 由 goToReader 注入的来源标记决定。
    //   [2026-10-23] 映射集中到 ActivityManager::readerReopenType(): 选择器来源→10, 列表来源→8, 文件浏览器→7, 其它→9。
    const uint8_t reopenType = activityManager.readerReopenType();
    NvsStore::instance().setReopenFile(reopenType, exitPath);
    // [2026-10-20] 软重启前弹"正在跳转"toast...(与 VRCode 范式一致)。
    GUI.drawPopup(renderer, tr(STR_JUMPING));
    delay(1200);  // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏可见
    silentRestart();                           // 软重启(整理堆碎片) → 重启后路由按 type=7/8 回上一界面
    return;                                    // ESP.restart() 为硬复位, 此处仅防御性收尾
  }

  // [2026-09-24] 周期内非首次(或特征码无效)也需推进 NVS 计数, 否则 5 周期永远卡在 skip 态,
  //   后续阅读再也不会触发上报; 仅推进计数、不连网(详见 ReadProgressReporter::consumeReadSlotIfActive)。
  ReadProgressReporter::consumeReadSlotIfActive();

  // [2026-09-04 新增] _prevFb 恢复 + 低堆兜底: 与 ImageViewer 同款, 保证下一界面不残留本页画面;
  //   若堆碎片化导致 ensure 失败, 走 silentRestart() 软重启整理后再由 reopenType==7/8/9 分支回文件浏览器 / 最近阅读界面 / 主页。
  if (!display.ensurePrevFrameBuffer()) {
    LOG_ERR("PDFR", "failed to restore _prevFb on exit, silent restart (return to browser: %s)", exitPath.c_str());
    // 软重启全程 ~2s 且期间屏幕保留旧画面, 先明示"正在跳转"避免用户以为按键无响应/死机。
    GUI.drawPopup(renderer, tr(STR_JUMPING));
    delay(1200);  // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏可见
    // [2026-09-24] 记住"上一级界面": 从最近阅读打开→type=8 回最近阅读; 从文件浏览器打开→type=7 回文件浏览器;
    //   其它入口(Home 继续阅读挂件 / PhonePush / Web / KOReader 同步)→type=9 回主页(而非错误地跳 sdcard)。reopenType 由 goToReader 注入的来源标记决定。
    //   [2026-10-23] 映射集中到 ActivityManager::readerReopenType(): 选择器来源→10, 列表来源→8, 文件浏览器→7, 其它→9。
    const uint8_t reopenType = activityManager.readerReopenType();
    NvsStore::instance().setReopenFile(reopenType, exitPath);
    silentRestart();  // 硬复位前仍走软重启整理堆碎片, 不返回
    return;           // ESP.restart() 为硬复位, 此处仅防御性收尾
  }
  display.forceFullClearNext();
}

void PdfReaderActivity::loop() {
  if (!pdf) {
    return;
  }

  // [2026-09-10] PDF 包含 progressive JPEG: 全屏提示页独占输入, 只接受 Back 退出。
  //   不响应翻页/确认键(提示页已写明"请在 PC 端转换", 用户能做的只有退出)。
  if (unsupportedFormatShown_) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Back) ||
        mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      onGoHome();
    }
    return;
  }

  // [2026-09-11] 临时提示(toast): 期间吞掉其它输入, 任意键或 2 秒后自动消失并重绘页面
  if (toastUntilMs_ != 0) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
        millis() >= toastUntilMs_) {
      toastUntilMs_ = 0;
      toastMsg_.clear();
      requestUpdate();
      return;
    }
    return;
  }

  const auto touch = ReaderUtils::detectTouchPageTurn(renderer, mappedInput);
  const bool atEndOfBook = currentPage >= pdf->getPageCount();

  // 全书读完页: 建议菜单存在时由它独占 Confirm/Back/方向键。
  if (atEndOfBook && endOfBookOptions.menuActive()) {
    std::string openPath;
    switch (endOfBookOptions.handleMenuInput(mappedInput, &openPath)) {
      case EndOfBookOptions::Action::OpenBook:
        activityManager.goToReader(openPath);
        return;
      case EndOfBookOptions::Action::GoHome:
        onGoHome();
        return;
      case EndOfBookOptions::Action::LastPage:
        currentPage = pdf->getPageCount() > 0 ? pdf->getPageCount() - 1 : 0;
        requestUpdate();
        return;
      case EndOfBookOptions::Action::Redraw:
        requestUpdate();
        return;
      case EndOfBookOptions::Action::None:
        break;
    }
  }

  if (ReaderUtils::handleBackNavigation(mappedInput, activityManager, pdf ? pdf->getPath().c_str() : "",
                                        {this, [](void* ctx) { static_cast<PdfReaderActivity*>(ctx)->onGoHome(); }})) {
    return;
  }

  // [2026-09-11] 短按确认键 → 打开 PDF 阅读器菜单(与 EPUB 同范式);
  //   全书读完菜单激活时由它独占输入, 不在此处再开菜单
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) &&
      !(atEndOfBook && endOfBookOptions.menuActive())) {
    openReaderMenu();
    return;
  }

  auto [prevTriggered, nextTriggered, fromTilt] = ReaderUtils::detectPageTurn(mappedInput);
  prevTriggered = prevTriggered || touch.prev;
  nextTriggered = nextTriggered || touch.next;
  {
    // 长按自动连翻(与 Xtc 阅读器一致): 按住方向键超过延迟后每隔一段时间自动翻一页。
    static ReaderUtils::AutoRepeatState s_autoRepeat;
    const auto repeat = ReaderUtils::detectAutoRepeatPageTurn(mappedInput, s_autoRepeat);
    prevTriggered = prevTriggered || repeat.prev;
    nextTriggered = nextTriggered || repeat.next;
  }
  // [2026-09-11] 自动翻页: 达到设定间隔则自动翻一页(菜单打开时本 loop 不运行, 故不会与菜单抢输入)
  if (autoTurnOption_ > 0 && !atEndOfBook) {
    const uint32_t intervalMs = autoTurnIntervalMs();
    if (intervalMs > 0 && millis() - autoTurnLastMs_ >= intervalMs) {
      autoTurnLastMs_ = millis();
      if (currentPage + 1 < pdf->getPageCount()) {
        currentPage++;
        requestUpdate();
        return;
      }
    }
  }

  if (!prevTriggered && !nextTriggered) {
    return;
  }

  if (currentPage >= pdf->getPageCount()) {
    if (endOfBookOptions.menuActive()) {
      return;  // 菜单已消费掉这次输入, 别再当翻页处理
    }
    if (nextTriggered) {
      onGoHome();
    } else {
      currentPage = pdf->getPageCount() - 1;
      requestUpdate();
    }
    return;
  }

  const unsigned long heldMs = (touch.prev || touch.next) ? touch.heldMs : mappedInput.getHeldTime();
  const bool skipPages =
      !fromTilt && SETTINGS.longPressButtonBehavior == SETTINGS.CHAPTER_SKIP && heldMs > ReaderUtils::SKIP_HOLD_MS;
  const int skipAmount = skipPages ? 10 : 1;

  if (prevTriggered) {
    currentPage = (currentPage >= static_cast<uint32_t>(skipAmount)) ? (currentPage - skipAmount) : 0;
    requestUpdate();
  } else if (nextTriggered) {
    // [2026-11-13 用户指令] 已在末页再按"下一页": 弹 toast"已经是最后一页"(STR_ALREADY_LAST_PAGE),
    //   不再置 pageCount 哨兵页跳"全书读完"屏, 停在末页。跨页跳(长按 skip=10)越界时钳回末页。
    const uint32_t pageCount = pdf->getPageCount();
    if (pageCount > 0 && currentPage >= pageCount - 1) {
      showToast(tr(STR_ALREADY_LAST_PAGE));
    } else {
      currentPage += skipAmount;
      if (currentPage >= pdf->getPageCount()) {
        currentPage = pdf->getPageCount() - 1;  // 钳回末页(原实现钳到 pageCount 哨兵 → End-of-book 屏)
      }
      requestUpdate();
    }
  }
}

void PdfReaderActivity::render(RenderLock&&) {
  if (!pdf) {
    return;
  }

  // [2026-09-10] PDF 包含 progressive JPEG 时的全屏提示页(替代 renderPage, 让用户进阅读器前知道问题)。
  //   复用 PdfReaderActivity 的字体 + clearScreen + displayBuffer 节奏, 跟其它提示页风格一致。
  //   文案三行: 标题 + progressive 数量解释 + 转换命令; 屏底只画 Back 提示(确认键不亮, 与提示语义一致)。
  if (unsupportedFormatShown_) {
    const int screenH = renderer.getScreenHeight();
    renderer.clearScreen();

    // 标题 — 居中, 用大号粗体, 紧贴屏上 1/3 处
    renderer.drawCenteredText(UI_12_FONT_ID, screenH / 3, tr(STR_PDF_PROGRESSIVE_TITLE), true, EpdFontFamily::BOLD);

    // 详细说明 — 居中, 标题下 30 像素。用 std::to_string 避免额外 include <cstdio>。
    const std::string detail = std::string(tr(STR_PDF_PROGRESSIVE_DETAIL_PREFIX)) +
                               std::to_string(progressiveImageCount_) +
                               tr(STR_PDF_PROGRESSIVE_DETAIL_SUFFIX);
    renderer.drawCenteredText(UI_12_FONT_ID, screenH / 3 + 30, detail.c_str());

    // 转换方法 — 第二行, 提示用户转 baseline(把目前支持的格式名告诉用户)
    // [2026-11-16] 两行提示迁入 i18n (STR_PDF_CONVERT_HINT / STR_PDF_CONVERT_COMMAND), 中英均可本地化。
    renderer.drawCenteredText(UI_12_FONT_ID, screenH / 3 + 55, tr(STR_PDF_CONVERT_HINT));
    renderer.drawCenteredText(UI_12_FONT_ID, screenH / 3 + 75, tr(STR_PDF_CONVERT_COMMAND));

    // 屏底 — 仅 Back 键可用(无确认键, 因为这里没什么可"确认")
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer();
    return;
  }

  if (currentPage >= pdf->getPageCount()) {
    // 作用: loadOnce(path) —— 扫描同目录书籍做"下一本"建议; 只能在 render(渲染任务)里调。
    endOfBookOptions.loadOnce(pdf->getPath());
    renderer.clearScreen();
    endOfBookOptions.render(renderer, mappedInput);
    renderer.displayBuffer();
    return;
  }

  renderPage();
  saveProgress();

  // [2026-09-11] 若有 toast, 在已绘制的当前页上叠加提示(短暂显示, 2 秒或任意键后由 loop 清除)
  if (toastUntilMs_ != 0) {
    GUI.drawPopup(renderer, toastMsg_.c_str());
    renderer.displayBuffer();
  }
}

void PdfReaderActivity::renderPage() {
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();

// ---- 路径 A: 命中 SD 页缓存 → 直接按行 memcpy 铺回帧缓冲(几十毫秒) ----
// 【为什么缓存图也要数墨点(自愈)】历史上若某次渲染时图像解码【静默失败】(见路径 B 注释),
//   那张全白 BMP 已被当作有效缓存写进 SD。此后每次翻到该页都走路径 A 直接 memcpy 白图,
//   【永远】不会再重新解码 —— 用户看到的就是"这一页永久空白、图再也出不来"。
//   故这里铺完缓存后验一次: 全白就判定为坏缓存, 删掉并继续走路径 B 重新解码自愈。
// [2026-09-09 起恢复=1] 页缓存已启用: 命中走 drawPageBmp 直接铺回帧缓冲(快路径, ~84ms); 未命中才走路径 B 全解。
//   [历史] 曾临时 =0 用于实测"每页直接解析"的纯解码速度(对比见本文件顶部注释), 现已改回 1 —— 翻页体验优先于测速。
#if PDFR_PAGE_CACHE_ENABLED
  if (pdf->isPageCached(currentPage) && pdf->drawPageBmp(renderer, currentPage, w, h)) {
    if (countInkBytes(renderer.getWriteTarget(), w, h) > 0) {
      LOG_DBG(kTag, "page %u from cache", static_cast<unsigned>(currentPage) + 1);
      renderStatusBar();
      ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
      return;
    }
    // 作用: Storage.remove(path) -> bool, 删除 SD 上文件; 文件不存在返回 false, 无害。
    LOG_ERR(kTag, "page %u cached BLANK - drop bad cache and re-render",
            static_cast<unsigned>(currentPage) + 1);
    Storage.remove(pdf->getPageBmpPath(currentPage).c_str());
    // 注意: drawPageBmp 已把白图铺进帧缓冲, 但路径 B 开头会 clearScreen(), 不会留下残留。
  }
#endif

  // ---- 路径 B: 首次渲染 → 解析内容流并把图画进帧缓冲, 然后落缓存 ----
  // ---- [2026-09-09 碎片堆救场] 解码前释放差分基准帧缓冲 _prevFb(~52KB 连续 DRAM) ----
  //   【为什么要释放】实机日志(236 页漫画): 碎片堆下 largest 只剩 7156B → FlateSource
  //   三级降级全败(流式 32KB 滑窗放不下、one-shot ~9KB state 也放不下)→ 页内容流解压
  //   失败被整体跳过 → 只剩未压缩 Form 在缺 cm 定位的状态下画 → 页面只出左上角一小块。
  //   释放 52KB 后 largest 抬到 ~50KB+: 解压器能正常分配, lib/Pdf 的"堆健康检查"
  //   (largest<42KB 才走 fb-loan 预解压)也不再触发, 不必依赖那条吃栈很深的救场路径。
  //   【代价】本次推屏没有差分基准 → 必须 forceFullClearNext() 走一次 GC 全清(黑闪 ~870ms),
  //   换来整页正确渲染 —— 已确认 PDF 翻页接受全刷。
  //   【恢复】displayBuffer() 入口会自动 ensure 重建 _prevFb(全白), 无需手动恢复;
  //   重建的基准是全白, 故必须配 forceFullClearNext 才不会与面板残留画面对齐出残影
  //   (见 lib/hal/HalDisplay.h 的 releasePrevFrameBuffer 注释)。
  // [2026-09-09] 先推一行 "Loading..." 到屏幕, 再进入阻塞解码:
  //   否则用户会停在【上一帧】(文件浏览器/旧页)长达数十秒, 看起来像卡死。
  //   墨水屏刷这行字很快(差分刷新), 之后才跑真正的解码。
  renderer.clearScreen();
  // 作用: drawCenteredText(...) —— 在屏幕正中央画一行 "Loading...", 提示用户正在解码。
  renderer.drawCenteredText(UI_12_FONT_ID, h / 2, tr(STR_LOADING), true, EpdFontFamily::BOLD);
  // 作用: displayBuffer() —— 立即把 "Loading..." 帧刷到墨水屏(不等后面数十秒的阻塞解码)。
  renderer.displayBuffer();

  {
    const size_t freeBefore = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    const size_t largestBefore = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    display.releasePrevFrameBuffer();
    renderer.forceFullClearNext();  // 基准已丢弃: 下一次 displayBuffer 强制 GC 全清(黑闪), 免差分残影
    LOG_INF(kTag, "released _prevFb before decode: free %u -> %u, largest %u -> %u bytes",
            static_cast<unsigned>(freeBefore),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
            static_cast<unsigned>(largestBefore),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
  }
  renderer.clearScreen();
  // 作用: resetTaskWatchdogIfSubscribed() —— 整页解析(含 JPEG 解码)可达数百毫秒~数秒,
  //   必须在进入前喂狗, 否则 TWDT(5s) 会直接复位。
  resetTaskWatchdogIfSubscribed();
  // 作用: millis() -> uint32_t: 返回系统启动到现在的毫秒数(约 49 天回绕), 来自 <Arduino.h>。
  //   这里只取差值, 回绕也不影响(无符号减法天然正确)。用途: 实测整页解析耗时。
  const uint32_t decodeStartMs = millis();
  const bool ok = pdf->renderPage(renderer, currentPage, w, h, &PdfReaderActivity::pickFont);
  // [2026-09-09] 纯解析耗时打点(不含推屏): 用于评估"不读缓存、每页直接解析"是否够快。
  //   对照值: SD 页缓存命中 = 一次 55KB memcpy, 约 84ms(含推屏前的绘制)。
  const uint32_t decodeMs = millis() - decodeStartMs;
  resetTaskWatchdogIfSubscribed();
  LOG_INF(kTag,
          "page %u decoded in %u ms (cache=%d, free=%u largest=%u)",
          static_cast<unsigned>(currentPage) + 1, static_cast<unsigned>(decodeMs),
          static_cast<int>(PDFR_PAGE_CACHE_ENABLED),
          static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
          static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));

  if (!ok) {
    LOG_ERR(kTag, "renderPage %u failed: %s", static_cast<unsigned>(currentPage) + 1,
            pdf->getLastError() ? pdf->getLastError() : "unknown");
    renderer.clearScreen();
    renderer.drawCenteredText(UI_12_FONT_ID, h / 2, tr(STR_CANNOT_RENDER_PAGE), true, EpdFontFamily::BOLD);
    renderer.displayBuffer();
    return;
  }

  // ---- 空白页防护: 一个像素都没画出来的帧【绝不】落 SD 缓存 ----
  // 【为什么必须有这段】lib/Pdf 的 renderPage 只要"解析到内容流"就返回 ok=true; 而图像解码失败
  //   (JPEGDEC new 不出来 / open 失败 / 渐进式 JPEG / Flate 流没解开 / Filter 不支持)在库内部是
  //   【静默跳过】的 —— 帧缓冲一片白, ok 却仍是 true。此时若照样落缓存, 这张全白 BMP 会被
  //   isPageCached() 当成有效缓存, 之后每次翻到该页都直接 memcpy 白图, 一次性的失败被【永久固化】
  //   成"这一页永远空白、图再也出不来" —— 正是用户报的现象。
  //   【做法】数墨点: 全白则不写缓存(下次进入会重新解码, 堆状态好时就能出图), 并打 ERR 带
  //   堆实况, 便于区分"堆不够"与"这张图本来就不支持"。
  // 【副作用】真正内容为空的页(如分隔页)也不落缓存, 只是每次重解一遍, 不影响正确性。
// [2026-09-09 起恢复=1] 页缓存已启用: 下面 #if 分支重新生效, 既读(命中 memcpy)也写(落 SD BMP)页缓存,
//   countInkBytes()/lastPageDegraded() 的【诊断日志价值】随之恢复; 若需再次对比"每页直接解析"速度, 临时把宏改回 0 即可。
#if PDFR_PAGE_CACHE_ENABLED
  if (countInkBytes(renderer.getWriteTarget(), w, h) == 0) {
    LOG_ERR(kTag, "page %u rendered BLANK (no ink) - skip cache; free=%u largest=%u err=%s",
            static_cast<unsigned>(currentPage) + 1,
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
            pdf->getLastError() ? pdf->getLastError() : "none");
    // 顺手删掉可能残留的同名旧缓存, 免得上一轮写坏的白图继续被命中。
    Storage.remove(pdf->getPageBmpPath(currentPage).c_str());
  } else if (pdf->lastPageDegraded()) {
    // ---- [2026-09-09] 降级渲染: 有墨点但内容不完整, 【绝不】落缓存 ----
    // 【现象】实机 log(4): 堆不足时 FlateSource 三级全败 → "content stream: inflate unavailable"
    //   → 内容流整体跳过, 只剩未压缩的 Form XObject 在缺 cm 定位的状态下画出来 → 整页只剩
    //   左上角一小块。renderPage 仍返回 true, 帧缓冲仍有墨点(故上面的 ==0 防护挡不住);
    //   这张坏图一旦落进 SD, 以后每次翻到该页都走快路径 memcpy, 【永远】不会再重解 ——
    //   一次性的堆不足被永久固化成"这一页永远只有一小块"。
    // 【做法】用 Pdf::lastPageDegraded() 识别, 拒绝落缓存, 并删掉同名旧缓存(清历史遗留)。
    //   下次翻回来会重新解码; 堆状态好时(如已释放 _prevFb)就能正常出整页。
    LOG_ERR(kTag, "page %u rendered DEGRADED (content stream not inflated) - skip cache; free=%u largest=%u",
            static_cast<unsigned>(currentPage) + 1,
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
    Storage.remove(pdf->getPageBmpPath(currentPage).c_str());
  } else {
    // 缓存必须在画状态栏【之前】写: 否则状态栏会被烘进页缓存, 之后每次翻回来都带一条。
    // 作用: savePageBmp(index, fb, w, h) —— 把帧缓冲原样存成 1bpp BMP(无旋转, 读回可直接铺)。
    pdf->savePageBmp(currentPage, renderer.getWriteTarget(), w, h);
  }
#else
  // 停用缓存时仍数一次墨点: 只打诊断日志, 【不读写 SD】。
  //   保留它的理由: ① 测速期间仍要能发现白页/坏页; ② 避免 countInkBytes 变成未使用函数告警。
  if (countInkBytes(renderer.getWriteTarget(), w, h) == 0) {
    LOG_ERR(kTag, "page %u rendered BLANK (no ink); free=%u largest=%u err=%s",
            static_cast<unsigned>(currentPage) + 1,
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
            pdf->getLastError() ? pdf->getLastError() : "none");
  }
#endif

  renderStatusBar();
  ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
}

void PdfReaderActivity::renderStatusBar() const {
  const uint32_t pageCount = pdf->getPageCount();
  const int displayPage = static_cast<int>(currentPage) + 1;
  const float progress = pageCount > 0 ? (static_cast<float>(displayPage) * 100.0f) / static_cast<float>(pageCount)
                                       : 0.0f;
  std::string title;
  if (SETTINGS.statusBarSpec().showsTitle()) {
    title = pdf->getTitle();
  }
  // 作用: GUI.drawStatusBar(renderer, 进度%, 当前页, 总页数, 标题) —— 与 TXT 阅读器同一形态。
  GUI.drawStatusBar(renderer, progress, displayPage, static_cast<int>(pageCount), title);
}

void PdfReaderActivity::saveProgress() const {
  uint8_t data[4];
  data[0] = currentPage & 0xFF;
  data[1] = (currentPage >> 8) & 0xFF;
  data[2] = (currentPage >> 16) & 0xFF;
  data[3] = (currentPage >> 24) & 0xFF;
  if (!ProgressFile::writeAtomic(pdf->getCachePath(), data, sizeof(data))) {
    LOG_ERR(kTag, "Failed to save progress: page %u", static_cast<unsigned>(currentPage));
  }
  // 同步已读百分比到"最近阅读"卡片(与 Xtc 阅读器同算法: 末页哨兵值要钳回末页)。
  const uint32_t pageCount = pdf->getPageCount();
  const uint32_t clampedPage = (pageCount > 0 && currentPage >= pageCount) ? pageCount - 1 : currentPage;
  RECENT_BOOKS.setProgress(pdf->getPath(), pdf->calculateProgress(clampedPage));
}

void PdfReaderActivity::loadProgress() {
  HalFile f;
  if (Storage.openFileForRead(kTag, pdf->getCachePath() + "/progress.bin", f)) {
    uint8_t data[4] = {0, 0, 0, 0};
    if (f.read(data, 4) == 4) {
      currentPage = data[0] | (data[1] << 8) | (data[2] << 16) | (data[3] << 24);
      LOG_DBG(kTag, "Loaded progress: page %u", static_cast<unsigned>(currentPage) + 1);
      if (currentPage >= pdf->getPageCount()) {
        currentPage = 0;  // 进度越界(书被换过) → 从头开始
      }
    }
    f.close();
  }
}

ScreenshotInfo PdfReaderActivity::getScreenshotInfo() const {
  ScreenshotInfo info;
  info.readerType = ScreenshotInfo::ReaderType::Pdf;
  if (pdf) {
    snprintf(info.title, sizeof(info.title), "%s", pdf->getTitle().c_str());
    // [2026-10-16] 填图书目录: 截图落到本书自身目录(FsHelpers::extractFolderPath 取 pdf 文件父目录)
    const std::string dir = FsHelpers::extractFolderPath(pdf->getPath());
    snprintf(info.directory, sizeof(info.directory), "%s", dir.c_str());
    const uint32_t pageCount = pdf->getPageCount();
    info.totalPages = static_cast<int>(pageCount);
    // 末页哨兵值(currentPage == pageCount)要钳回末页, 避免算出越界进度。
    const uint32_t clampedPage = (pageCount > 0 && currentPage >= pageCount) ? pageCount - 1 : currentPage;
    info.progressPercent = pdf->calculateProgress(clampedPage);
    info.currentPage = static_cast<int>(clampedPage) + 1;
  } else {
    info.currentPage = static_cast<int>(currentPage) + 1;
  }
  return info;
}

// =====================================================================
// [2026-09-11] 菜单 / 自动翻页 / 累计时长 / 壁纸 相关实现
// =====================================================================

void PdfReaderActivity::openReaderMenu() {
  const uint32_t pageCount = pdf->getPageCount();
  const int displayPage = static_cast<int>(currentPage) + 1;
  const uint8_t progress = pdf->calculateProgress(currentPage);
  // 实时累计: 已存秒数 + 本次会话已过的秒数
  const uint32_t liveSeconds = readingSecondsTotal_ + (millis() - sessionStartMs_) / 1000;
  // 作用: startActivityForResult(...) —— 把菜单压栈, 其 result 经 lambda 回传(复用工程通用 MenuResult)。
  //   menu.action 选中动作, menu.pageTurnOption 自动翻页间隔(即使取消也回传当前值)
  startActivityForResult(
      std::make_unique<PdfReaderMenuActivity>(renderer, mappedInput, pdf->getTitle(), liveSeconds,
                                              static_cast<int>(progress), displayPage, static_cast<int>(pageCount),
                                              autoTurnOption_),
      [this](const ActivityResult& result) {
        // 作用: std::holds_alternative —— 判断 result.data 当前实际承载的变体类型。
        //   GO_TO 跳转页由菜单直接回传 PageResult，其它动作回传 MenuResult。
        if (std::holds_alternative<PageResult>(result.data)) {
          const auto& pr = std::get<PageResult>(result.data);
          const uint32_t pageCount = pdf->getPageCount();
          if (pageCount > 0) {
            // 输入是 1-indexed 显示页，currentPage 内部为 0-indexed，故 -1。
            uint32_t page = (pr.page > 0) ? pr.page - 1 : 0;
            if (page >= pageCount) page = pageCount - 1;
            currentPage = page;
            requestUpdate();
          }
          return;
        }
        const auto& menu = std::get<MenuResult>(result.data);
        // 自动翻页间隔总是应用(取消也回传当前值, 等价于"不改设置")
        autoTurnOption_ = menu.pageTurnOption;
        autoTurnLastMs_ = millis();
        if (!result.isCancelled) {
          onReaderMenuConfirm(static_cast<PdfReaderMenuActivity::MenuAction>(menu.action));
        }
      });
}

void PdfReaderActivity::onReaderMenuConfirm(PdfReaderMenuActivity::MenuAction action) {
  switch (action) {
    case PdfReaderMenuActivity::MenuAction::BLUETOOTH:
      // 蓝牙线不处理: 仅提示不支持(对应语言文案)
      showToast(tr(STR_BLUETOOTH_UNSUPPORTED));
      break;
    case PdfReaderMenuActivity::MenuAction::CHAPTER:
      // PDF 无大纲: 提示"无章节"(需对应当前语言)
      showToast(tr(STR_NO_CHAPTERS));
      break;
    case PdfReaderMenuActivity::MenuAction::SET_AS_WALLPAPER:
    case PdfReaderMenuActivity::MenuAction::SET_AS_COVER:
      // 设为壁纸 / 设为封面: 当前均实现为"把当前页存为 SleepActivity 背景"(用户决策)
      if (setCurrentPageAsSleepWallpaper()) {
        showToast(tr(STR_SLEEP_IMG_SET));
      } else {
        showToast(tr(STR_SLEEP_IMG_FAIL));
      }
      break;
    case PdfReaderMenuActivity::MenuAction::GO_TO:
      // 跳转页已在 PdfReaderMenuActivity 内通过 PageJumpPopup 直接处理并回传 PageResult，
      // 不会走到这里；保留 case 仅为了让 switch 覆盖完整。
      break;
    case PdfReaderMenuActivity::MenuAction::EXIT_READING:
      onGoHome();
      return;
    case PdfReaderMenuActivity::MenuAction::AUTO_PAGE_TURN:
      // 仅弹窗选值, 已在 openReaderMenu 回传里应用, 这里无需额外动作
      break;
  }
}

void PdfReaderActivity::showToast(const char* msg) {
  toastMsg_ = msg;
  toastUntilMs_ = millis() + 2000;
  requestUpdate();
}

uint32_t PdfReaderActivity::autoTurnIntervalMs() const {
  // autoTurnOption_ 为间隔秒数(2..60); 转为毫秒间隔。0 或越界 → 0(不自动翻页)。
  if (autoTurnOption_ == 0 || autoTurnOption_ > 60) return 0;
  return static_cast<uint32_t>(autoTurnOption_) * 1000UL;
}

uint32_t PdfReaderActivity::loadReadingSeconds() const {
  if (!pdf) return 0;
  const std::string path = pdf->getCachePath() + "/reading_time.bin";
  HalFile f;
  // 作用: Storage.openFileForRead(tag, path, HalFile&) —— 以只读打开 SD 文件; 不存在返回 false。
  if (Storage.openFileForRead(kTag, path.c_str(), f)) {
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

void PdfReaderActivity::saveReadingSeconds(uint32_t totalSeconds) {
  if (!pdf) return;
  const std::string path = pdf->getCachePath() + "/reading_time.bin";
  HalFile f;
  // 作用: Storage.openFileForWrite(tag, path, HalFile&) —— 以覆盖写打开 SD 文件(不存在则创建)。
  if (!Storage.openFileForWrite(kTag, path.c_str(), f)) {
    LOG_ERR(kTag, "Failed to open reading_time.bin for write");
    return;
  }
  const uint8_t data[4] = {static_cast<uint8_t>(totalSeconds & 0xFF),
                            static_cast<uint8_t>((totalSeconds >> 8) & 0xFF),
                            static_cast<uint8_t>((totalSeconds >> 16) & 0xFF),
                            static_cast<uint8_t>((totalSeconds >> 24) & 0xFF)};
  if (f.write(data, 4) != 4) {
    LOG_ERR(kTag, "Failed to write reading_time.bin");
  }
  f.close();
}

bool PdfReaderActivity::copyFile(const char* src, const char* dst) {
  HalFile in;
  // 作用: Storage.openFileForRead / openFileForWrite + HalFile::read/write —— 512B 分块拷贝, 避免大缓冲占 DRAM。
  if (!Storage.openFileForRead("PDF", src, in)) {
    LOG_ERR(kTag, "copyFile: cannot open src %s", src);
    return false;
  }
  HalFile out;
  if (!Storage.openFileForWrite("PDF", dst, out)) {
    in.close();
    LOG_ERR(kTag, "copyFile: cannot open dst %s", dst);
    return false;
  }
  uint8_t buf[512];
  while (true) {
    const int n = in.read(buf, sizeof(buf));
    if (n <= 0) break;
    if (out.write(buf, n) != n) {
      in.close();
      out.close();
      Storage.remove(dst);
      LOG_ERR(kTag, "copyFile: write failed");
      return false;
    }
  }
  in.close();
  out.close();
  return true;
}

bool PdfReaderActivity::setCurrentPageAsSleepWallpaper() {
  if (!pdf) return false;
  const std::string src = pdf->getPageBmpPath(currentPage);
  const char* dst = "/.aireader/sleep_wallpaper.bmp";
  // 当前页必须已渲染并落到 SD 缓存(否则没有可复制的图)
  if (!Storage.exists(src.c_str())) {
    LOG_ERR(kTag, "Page BMP not cached, cannot set wallpaper: %s", src.c_str());
    return false;
  }
  if (!copyFile(src.c_str(), dst)) {
    return false;
  }
  // 写入成功即把休眠屏模式切到 Custom, 使壁纸立即生效(与 SleepImagePickerActivity::setWallpaper 同策略)
  SETTINGS.sleepScreen = CrossPointSettings::SLEEP_SCREEN_MODE::CUSTOM;
  SETTINGS.saveToFile();
  return true;
}
