#include "BookCacheUtils.h"

#include <Epub.h>
#include <FsHelpers.h>
#include <HalStorage.h>  // 作用: 全局 Storage —— open()/removeDir() 用于遍历并删除 /.aireader 下的 pdf_* 缓存目录
#include <Logging.h>
#include <Mobi.h>  // Mobi::tempEpubPathFor: 由 .mobi 路径推导其重组临时 EPUB 路径, 以便清理 Epub 缓存
#include <Pdf.h>
#include <Txt.h>
#include <Xtc.h>

bool isBookCacheDirectoryName(const char* name) {
  if (!name) {
    return false;
  }

  constexpr char EPUB_PREFIX[] = "epub_";
  constexpr char TXT_PREFIX[] = "txt_";
  constexpr char XTC_PREFIX[] = "xtc_";
  constexpr char PDF_PREFIX[] = "pdf_";

  return strncmp(name, EPUB_PREFIX, std::size(EPUB_PREFIX) - 1) == 0 ||
         strncmp(name, TXT_PREFIX, std::size(TXT_PREFIX) - 1) == 0 ||
         strncmp(name, XTC_PREFIX, std::size(XTC_PREFIX) - 1) == 0 ||
         strncmp(name, PDF_PREFIX, std::size(PDF_PREFIX) - 1) == 0;
}

void clearBookCache(const std::string& path) {
  if (FsHelpers::hasEpubExtension(path)) {
    Epub(path, "/.aireader").clearCache();
  } else if (FsHelpers::hasXtcExtension(path)) {
    Xtc(path, "/.aireader").clearCache();
  } else if (FsHelpers::hasTxtExtension(path)) {
    Txt(path, "/.aireader").clearCache();
  } else if (FsHelpers::hasMobiExtension(path)) {
    // MOBI 的渲染缓存挂在重组临时 EPUB 上(缓存目录仍为 "epub_" 前缀),
    // 用同一路径哈希推导临时 EPUB 路径并清理其 Epub 缓存。
    Epub(Mobi::tempEpubPathFor(path, "/.aireader"), "/.aireader").clearCache();
  } else if (FsHelpers::hasPdfExtension(path)) {
    // PDF 的缓存是"逐页渲染好的 1bpp BMP"(每页约 55KB), 一本书几百页就是十几 MB,
    // 删书时必须清掉, 否则 /.aireader 会被孤儿缓存撑满。
    Pdf(path, "/.aireader").clearCache();
  } else {
    return;
  }
    LOG_DBG("BookCache", "Done checking metadata cache for: %s", path.c_str());
}

void clearAllPdfCaches(int* clearedOut, int* failedOut) {
  int cleared = 0;
  int failed = 0;

  // 作用: Storage.open(path) —— 打开 /.aireader 目录句柄(返回 HalDir 对象, 失败返回空/非目录)。
  //   缓存根目录不存在(从未打开过任何 PDF)时直接返回, 视为"0 个待清", 不报错。
  auto root = Storage.open("/.aireader");
  if (!root || !root.isDirectory()) {
    LOG_DBG("BookCache", "clearAllPdfCaches: /.aireader missing or not a dir (nothing to clear)");
    if (root) {
      root.close();
    }
    if (clearedOut) {
      *clearedOut = 0;
    }
    if (failedOut) {
      *failedOut = 0;
    }
    return;
  }

  // 作用: root.openNextFile() 迭代 /.aireader 下每个条目; file.getName(buf, size) 取条目名;
  //   file.isDirectory() 区分目录/文件; 仅对 "pdf_" 前缀目录执行删除。
  //   注意: 删除前必须先 close() 该条目句柄, 否则 removeDir 在部分 FATFS 实现上会失败(句柄占用)。
  constexpr char PDF_PREFIX[] = "pdf_";
  char name[128];
  for (auto file = root.openNextFile(); file; file = root.openNextFile()) {
    file.getName(name, sizeof(name));
    // 作用: strncmp(name, "pdf_", 4) == 0 判断是否为 PDF 缓存目录(逐页 BMP 的父目录)。
    if (file.isDirectory() && strncmp(name, PDF_PREFIX, std::size(PDF_PREFIX) - 1) == 0) {
      const String fullPath = "/.aireader/" + String(name);
      file.close();
      // 作用: Storage.removeDir(path) —— 递归删除整目录(含内部所有 page_N.bmp)。成功返回 true。
      if (Storage.removeDir(fullPath.c_str())) {
        cleared++;
        LOG_DBG("BookCache", "clearAllPdfCaches: removed %s", fullPath.c_str());
      } else {
        failed++;
        LOG_ERR("BookCache", "clearAllPdfCaches: failed to remove %s", fullPath.c_str());
      }
    } else {
      file.close();
    }
  }
  root.close();

  // 作用: 把统计通过出参返回, 供 CMD:CPDF 回显 / ClearCacheActivity 记录。
  if (clearedOut) {
    *clearedOut = cleared;
  }
  if (failedOut) {
    *failedOut = failed;
  }
  LOG_INF("BookCache", "clearAllPdfCaches: cleared=%d failed=%d", cleared, failed);
}

void clearAllBookCaches(int* clearedOut, int* failedOut) {
  int cleared = 0;
  int failed = 0;

  // 作用: Storage.open("/.aireader") —— 打开持久化根目录句柄; 目录不存在(从未打开过任何书)时
  //       直接返回, 视为 0 个待清, 不报错。
  auto root = Storage.open("/.aireader");
  if (!root || !root.isDirectory()) {
    LOG_DBG("BookCache", "clearAllBookCaches: /.aireader missing or not a dir (nothing to clear)");
    if (root) {
      root.close();
    }
    if (clearedOut) {
      *clearedOut = 0;
    }
    if (failedOut) {
      *failedOut = 0;
    }
    return;
  }

  // 作用: root.openNextFile() 迭代 /.aireader 下每个条目; file.getName(buf,size) 取条目名;
  //       file.isDirectory() 区分目录/文件; 仅对 isBookCacheDirectoryName 命中的书型缓存目录删除
  //       (epub_/txt_/xtc_/pdf_ 前缀; 不碰 settings.json/recent.json/bookmarks/ 等配置)。
  //       注意: 删除前必须先 close() 该条目句柄, 否则 FATFS 在部分实现上删除会失败(句柄占用)。
  char name[128];
  for (auto file = root.openNextFile(); file; file = root.openNextFile()) {
    file.getName(name, sizeof(name));
    const bool isDir = file.isDirectory();
    const bool isBookCache = isBookCacheDirectoryName(name);
    file.close();  // 必须先关句柄再删, 否则 FATFS 删除失败
    if (isDir && isBookCache) {
      const String fullPath = "/.aireader/" + String(name);
      // 作用: Storage.removeDir(path) —— 递归删除整目录(含内部 index.bin / page_N.bmp 等)。成功返回 true。
      if (Storage.removeDir(fullPath.c_str())) {
        cleared++;
        LOG_DBG("BookCache", "clearAllBookCaches: removed %s", fullPath.c_str());
      } else {
        failed++;
        LOG_ERR("BookCache", "clearAllBookCaches: failed to remove %s", fullPath.c_str());
      }
    }
  }
  root.close();

  // 作用: 把统计通过出参返回, 供 CMD:CLEARBOOKS 回显。
  if (clearedOut) {
    *clearedOut = cleared;
  }
  if (failedOut) {
    *failedOut = failed;
  }
  LOG_INF("BookCache", "clearAllBookCaches: cleared=%d failed=%d", cleared, failed);
}

// [2026-11-23 恢复出厂 TWDT 修复(方案A)] 逐文件喂狗的递归删除。
//   背景: 旧实现顶层目录条目走 Storage.removeDir → SDCardManager::removeDir →
//   sdRemoveDirChildren(SdFat 句柄黑盒递归), 一个缓存目录内几百上千个文件在一次调用里删完,
//   clearAllReaderCache 的"每顶层条目喂一次 TWDT"在这次调用期间完全够不着; 删除 >5s
//   (CONFIG_ESP_TASK_WDT_TIMEOUT_S=5 + PANIC=y) 即 abort 重启(2026-11-23 真机实测: 恢复出厂
//   删到第 4 个条目时 TWDT abort, bookmarks/索引缓存/NVS 清除全部中断 → "半重置")。
//   本函数把删除拆到"每个文件/空目录"粒度, 每次删除前喂一次 TWDT —— 单次 SD unlink 最坏
//   几百 ms, 远小于 5s 窗口。语义对齐 Storage.removeDir: 删除 path 整个目录(内容+目录本身)。
//   计数口径: 内部每个文件/目录各计 1 次 cleared/failed(比旧"顶层条目=1"更细, 仅供日志诊断)。
// 【返回值】目录及其全部内容是否全部删除成功(个别条目失败不影响继续删兄弟条目)。
static bool recursiveRemoveDirWithWdt(const String& path, const std::function<void()>& progressCb,
                                      int& cleared, int& failed, int depth) {
  // 深度保险: FAT 无符号链接, 正常缓存目录 ≤3 层; 超限视为异常放弃该子树, 防失控递归。
  constexpr int kMaxDepth = 16;
  if (depth >= kMaxDepth) {
    failed++;
    LOG_ERR("BookCache", "recursiveRemove: depth limit %d reached at %s", kMaxDepth, path.c_str());
    return false;
  }

  auto dir = Storage.open(path.c_str());
  if (!dir || !dir.isDirectory()) {
    if (dir) {
      dir.close();
    }
    failed++;
    LOG_ERR("BookCache", "recursiveRemove: cannot open dir %s", path.c_str());
    return false;
  }

  bool allOk = true;
  int subtreeCleared = 0;
  char name[128];
  for (auto file = dir.openNextFile(); file; file = dir.openNextFile()) {
    file.getName(name, sizeof(name));
    const bool isDir = file.isDirectory();
    file.close();  // 先关句柄再删, 否则 FATFS 删除失败
    if (progressCb) {
      progressCb();  // 每次删除前喂 TWDT —— 粒度=单文件/单空目录, 最坏 I/O 远小于窗口
    }
    const String childPath = path + "/" + name;
    if (isDir) {
      const bool ok = recursiveRemoveDirWithWdt(childPath, progressCb, cleared, failed, depth + 1);
      allOk = allOk && ok;
    } else if (Storage.remove(childPath.c_str())) {
      cleared++;
      subtreeCleared++;
    } else {
      failed++;
      allOk = false;
      LOG_ERR("BookCache", "recursiveRemove: failed to remove file %s", childPath.c_str());
    }
  }
  dir.close();

  // 内容已清空, 删目录本身(rmdir 仅删空目录)
  if (progressCb) {
    progressCb();
  }
  if (Storage.rmdir(path.c_str())) {
    cleared++;
    subtreeCleared++;
  } else {
    failed++;
    allOk = false;
    LOG_ERR("BookCache", "recursiveRemove: rmdir failed %s", path.c_str());
  }
  LOG_DBG("BookCache", "recursiveRemove: %s done (%d entries, ok=%d)", path.c_str(), subtreeCleared, allOk);
  return allOk;
}

void clearAllReaderCache(int* clearedOut, int* failedOut, const std::function<void()>& progressCb) {
  int cleared = 0;
  int failed = 0;

  // 作用: Storage.open("/.aireader") —— 打开持久化根目录句柄; 目录不存在(从未用过阅读器)时
  //       直接返回, 视为 0 个待清, 不报错。
  auto root = Storage.open("/.aireader");
  if (!root || !root.isDirectory()) {
    LOG_DBG("BookCache", "clearAllReaderCache: /.aireader missing or not a dir (nothing to clear)");
    if (root) {
      root.close();
    }
    if (clearedOut) {
      *clearedOut = 0;
    }
    if (failedOut) {
      *failedOut = 0;
    }
    return;
  }

  // 作用: root.openNextFile() 迭代 /.aireader 下每个条目; file.getName(buf,size) 取条目名;
  //       file.isDirectory() 区分目录/文件; 目录→逐文件喂狗递归删除、文件→remove 删除。
  //       注意: 删除前必须先 close() 该条目句柄, 否则 FATFS 在部分实现上删除会失败(句柄占用)。
  // [2026-11-23 方案A] 目录不再走 Storage.removeDir 黑盒(内部无喂狗点, 大目录 >5s 即 TWDT
  //       abort 重启), 改走 recursiveRemoveDirWithWdt —— 喂狗粒度细化到每个文件/空目录。
  char name[128];
  for (auto file = root.openNextFile(); file; file = root.openNextFile()) {
    file.getName(name, sizeof(name));
    const String fullPath = "/.aireader/" + String(name);
    const bool isDir = file.isDirectory();
    file.close();  // 必须先关句柄再删, 否则 FATFS 删除失败
    if (isDir) {
      // 递归内部已按每条目喂狗+计数, 这里不再重复计顶层条目。
      recursiveRemoveDirWithWdt(fullPath, progressCb, cleared, failed, 0);
    } else {
      const bool ok = Storage.remove(fullPath.c_str());
      if (progressCb) {
        progressCb();
      }
      if (ok) {
        cleared++;
        LOG_DBG("BookCache", "clearAllReaderCache: removed %s", fullPath.c_str());
      } else {
        failed++;
        LOG_ERR("BookCache", "clearAllReaderCache: failed to remove %s", fullPath.c_str());
      }
    }
  }
  root.close();

  // 作用: Storage.ensureDirectoryExists("/.aireader") —— 删除全部内容后重建空根目录,
  //       保证后续 /.aireader 访问(ensure/读写)不因目录缺失而失败。
  Storage.ensureDirectoryExists("/.aireader");

  if (clearedOut) {
    *clearedOut = cleared;
  }
  if (failedOut) {
    *failedOut = failed;
  }
  LOG_INF("BookCache", "clearAllReaderCache: cleared=%d failed=%d", cleared, failed);
}

void clearAllReaderCacheKeepUserData(int* clearedOut, int* failedOut) {
  // [2026-10-26 用户要求] 设置→清除缓存改用本函数: 图书索引(epub_*/txt_*/xtc_*/pdf_*)、
  //   最近阅读+翻页进度(recent.json)、当前书翻页记忆(state.json)【不清】; 其余照旧全删。
  int cleared = 0;
  int failed = 0;

  // 作用: Storage.open("/.aireader") —— 打开持久化根目录句柄; 目录不存在时 0 待清直接返回。
  auto root = Storage.open("/.aireader");
  if (!root || !root.isDirectory()) {
    LOG_DBG("BookCache", "clearAllReaderCacheKeepUserData: /.aireader missing (nothing to clear)");
    if (root) {
      root.close();
    }
    if (clearedOut) {
      *clearedOut = 0;
    }
    if (failedOut) {
      *failedOut = 0;
    }
    return;
  }

  // 保留名单: 书型缓存目录(isBookCacheDirectoryName 判定) + 两个用户数据文件。
  //   recent.json —— 最近阅读列表 + 每本书已读进度百分比(RECENT_BOOKS.setProgress 翻页时写入);
  //   state.json  —— 当前打开书(openEpubPath)/睡前界面记忆/壁纸轮换环形缓冲。
  constexpr char KEEP_RECENT[] = "recent.json";
  constexpr char KEEP_STATE[] = "state.json";

  char name[128];
  for (auto file = root.openNextFile(); file; file = root.openNextFile()) {
    file.getName(name, sizeof(name));
    const bool isDir = file.isDirectory();
    // 命中保留名单则跳过(不删): 图书索引目录 / recent.json / state.json。
    const bool keep = (isDir && isBookCacheDirectoryName(name)) ||
                      strncmp(name, KEEP_RECENT, std::size(KEEP_RECENT)) == 0 ||
                      strncmp(name, KEEP_STATE, std::size(KEEP_STATE)) == 0;
    file.close();  // 必须先关句柄再删, 否则 FATFS 删除失败
    if (keep) {
      LOG_DBG("BookCache", "clearAllReaderCacheKeepUserData: keep %s", name);
      continue;
    }
    const String fullPath = "/.aireader/" + String(name);
    const bool ok = isDir ? Storage.removeDir(fullPath.c_str()) : Storage.remove(fullPath.c_str());
    if (ok) {
      cleared++;
      LOG_DBG("BookCache", "clearAllReaderCacheKeepUserData: removed %s", fullPath.c_str());
    } else {
      failed++;
      LOG_ERR("BookCache", "clearAllReaderCacheKeepUserData: failed to remove %s", fullPath.c_str());
    }
  }
  root.close();
  // 注: 不重建空根目录(目录未删空, ensureDirectoryExists 无必要且避免多余 flash 写)。

  if (clearedOut) {
    *clearedOut = cleared;
  }
  if (failedOut) {
    *failedOut = failed;
  }
  LOG_INF("BookCache", "clearAllReaderCacheKeepUserData: cleared=%d failed=%d", cleared, failed);
}
