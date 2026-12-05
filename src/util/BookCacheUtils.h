#pragma once

#include <functional>
#include <string>

// Clears the reading cache for a book file if its extension is recognised
// (EPUB, XTC, or TXT). Does nothing for other file types.
void clearBookCache(const std::string& path);

// Returns true if the directory name matches a book cache entry.
bool isBookCacheDirectoryName(const char* name);

// 【作用】清除 SD 卡上所有 PDF 阅读缓存目录(/.aireader/pdf_*)。
//   PDF 阅读器把每页渲染好的 1bpp BMP 缓存在 /.aireader/pdf_<hash>/page_N.bmp,
//   调试期间换固件/改二值化参数后, 旧固件渲染的坏页(如 Bayer 棋盘格)会被固化进缓存,
//   重烧新固件仍命中旧缓存 → 显示不出预期效果。此函数批量删除所有 pdf_ 前缀目录, 强制下次重渲染。
//   用于 CMD:CPDF 与设置→清除缓存(独立一步, 让 PDF 清除可见且不被其它逻辑改动漏掉)。
// 【入参】clearedOut / failedOut —— 可选出参, 返回被清除 / 删除失败的目录数; 传 nullptr 则不统计。
// 【返回值】无(统计通过出参返回)。/.aireader 不存在或不是目录时两者均置 0 直接返回。
void clearAllPdfCaches(int* clearedOut = nullptr, int* failedOut = nullptr);

// 【作用】清除 /.aireader 下【所有书型】的缓存/索引目录(epub_/txt_/xtc_/pdf_ 前缀), 但保留
//   settings.json / state.json / wifi.json / bookmarks/ / recent.json 等用户配置与记录。
//   与 CMD:CLEARREADER(全清, 连配置一起删)区分: 本函数只清"每本书自己的分页索引与渲染缓存",
//   不动全局配置——适合"换固件后想强制所有书重排索引/重渲, 但保留阅读进度与书签"的调试场景。
//   各书型的"索引"即其缓存目录本身(TXT=index.bin 所在 txt_<hash>/、EPUB/XTC/PDF=各自 epub_/xtc_/pdf_<hash>/),
//   删目录即强制下次打开该书时重新构建。MOBI 的缓存挂在重组临时 EPUB 的 epub_ 前缀下, 一并被清。
//   用于 CMD:CLEARBOOKS。复用 isBookCacheDirectoryName 判定前缀, 覆盖全部四种书型。
// 【入参】clearedOut / failedOut —— 可选出参, 返回被清除 / 删除失败的目录数; 传 nullptr 则不统计。
// 【返回值】无(统计通过出参返回)。/.aireader 不存在或不是目录时两者均置 0 直接返回。
void clearAllBookCaches(int* clearedOut = nullptr, int* failedOut = nullptr);

// 【作用】清除 /.aireader 目录下的【全部内容】(所有文件 + 子目录), 然后重建空根目录。
//   调试专用: 等价于"彻底清空阅读器持久化数据", 比 CMD:CPDF / 设置→清除阅读缓存更彻底——
//   后者只删书稿缓存目录(epub_*/txt_*/xtc_*/pdf_*)并重置 NVS/设置, 本函数连同 settings.json/
//   state.json/wifi.json/bookmarks/recent.json 等一并删除。用于彻底重置设备状态、排查缓存类
//   疑难(如早前坏固件写入的 section 缓存导致 EPUB 封面不显示)。
//   注意: 仅删除 /.aireader 之【内】条目, 不删 /.aireader 本身(删除后立刻重建空目录);
//   运行中内存单例(SETTINGS/RECENT_BOOKS/NVS 镜像)仍持旧数据, 下次 save 会重写对应文件, 属预期。
// 【入参】clearedOut / failedOut —— 可选出参, 返回被移除条目数 / 删除失败数; 传 nullptr 则不统计。
//        progressCb —— 可选进度回调(2026-10-26 "恢复出厂设置"接入): 每删除一个条目回调一次。
//        恢复出厂会连图书索引目录一起全删(条目远多于"清除缓存"), SD I/O 可能超 5s TWDT 窗口,
//        调用方在回调里喂看门狗(resetTaskWatchdogIfSubscribed)。传 nullptr 则不回调(原行为)。
// 【返回值】无。
void clearAllReaderCache(int* clearedOut = nullptr, int* failedOut = nullptr,
                         const std::function<void()>& progressCb = nullptr);

// 【作用】清除 /.aireader 下除"用户图书数据"以外的全部条目(设置→清除缓存专用, 2026-10-26 用户要求):
//   【保留】① epub_*/txt_*/xtc_*/pdf_* 书型缓存目录 = 图书索引/分页缓存(不删, 下次打开秒开);
//           ② recent.json = 最近阅读列表 + 每本书已读进度百分比(翻页记录);
//           ③ state.json = 当前打开书记忆(openEpubPath)/睡前界面记忆/壁纸轮换缓冲。
//   【照删】bookmarks/、settings.json、wifi.json、opds.json、cloud_dl_state.json、壁纸文件等其余条目。
//   与 clearAllReaderCache(全量清, CMD:CLEARREADER 诊断用)区分: 本函数是设置页"清除缓存"的保留版。
// 【入参】clearedOut / failedOut —— 可选出参, 返回被移除条目数 / 删除失败数; 传 nullptr 则不统计。
// 【返回值】无。/.aireader 不存在时两者均置 0 直接返回。
void clearAllReaderCacheKeepUserData(int* clearedOut = nullptr, int* failedOut = nullptr);
