#include "FileBrowserActivity.h"

#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Memory.h>
#include <SDCardManager.h>  // SdMan(SD 卡管理器); 本文件已不再调用其空间接口(freeClusterCount 全扫)

#include <algorithm>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "I18nKeys.h"
#include "FontInstaller.h"        // 字体文件名/魔数校验(isValidFamilyName / validateCpfontFile / validateFontBundleFile)——仅校验, 不拷贝
#include "SilentRestart.h"        // silentRestart(skipBlackFlash): 字体原地激活写盘后静默重启, 按记录路径重新加载
#include "SdCardFontSystem.h"     // 全局 sdFontSystem：取 registry() 给 FontInstaller 做文件魔数校验
#include "NvsStore.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookCacheUtils.h"

namespace {
constexpr unsigned long GO_HOME_MS = 1000;
// [2026-09-20] 长按 Confirm 弹出文件操作菜单的阈值; 与 RecentBooksActivity / PhonePushActivity 一致(1000ms)。
constexpr unsigned long LONG_PRESS_MS = 1000;
constexpr size_t NAME_BUFFER_SIZE = 500;

// [2026-11-14 修 SD 列表跨页环绕不刷新] SD 文件列表的【唯一行高口径】。
//   drawFileBrowserContent() 给 GUI.drawList 传 rowHeightOverride=60(升 14pt 字号),
//   LyraTheme::drawList 因此按 contentHeight/60 分页(实机 rows=9); 但 loop() 以前用
//   UITheme::getNumberOfItemsPerPage(hasSubtitle=false) 按主题默认 40px 算出 14 行/页,
//   滑动冻结视口 / 长按翻页 / 触摸命中全部与真实分页错位。这里定义成编译期常量,
//   绘制、分页、命中三处共用; constexpr 进 rodata, 不占 .dram0.bss/.data/.noinit。
constexpr int kFileBrowserRowHeight = 60;

// 把操作菜单的组成(文件还是目录、是否图片、是否字体文件)映射成各项的 0-based 索引。
// 普通文件 open 永远是 0; wallpaper 仅图片文件有(否则 -1); 字体文件(.cpfont/.font)无"打开",
//   首项是 importFont(否则 -1)。之后固定是 rename/move/delete/cancel。
// openFileMenu(构造菜单)与 handleFileMenuSelection(解析选中项)都必须用同一套映射, 故抽成单点。
struct MenuIndex {
  int open = 0;
  int wallpaper = -1;
  int importFont = -1;
  int rename = -1;
  int move = -1;
  int del = -1;
  int cancel = -1;
};
MenuIndex computeMenuIndex(bool isFolder, bool isImage, bool isFont) {
  MenuIndex m;
  int i = 0;
  if (isFont) {
    // 字体文件: 非书, 没有"打开"; 首项是"导入字体", open 置 -1 防止与 importFont(同为 idx 0)冲突。
    m.open = -1;
    m.importFont = i++;
  } else {
    m.open = i++;
    if (isImage) m.wallpaper = i++;
  }
  m.rename = i++;
  m.move = i++;
  m.del = i++;
  m.cancel = i++;
  return m;
}

// 把 "/a/b/c" 或 "/a/b/c/" 拆成 ("/a/b", "c")。末尾 '/' 视为目录, 先去掉。
std::pair<std::string, std::string> splitDirBase(std::string p) {
  if (!p.empty() && p.back() == '/') p.pop_back();
  const size_t pos = p.find_last_of('/');
  if (pos == std::string::npos) return {"", p};
  return {p.substr(0, pos), p.substr(pos + 1)};
}

// 把 "name.ext" 拆成 ("name", ".ext")。仅取最后一个 '.' 之后的部分作为扩展名(与 getFileExtension 一致);
//   dot 在 0 位(以 '.' 开头的隐藏文件, 如 ".hidden")或不存在时视为无扩展名, 返回 (原串, "")。
//   重命名时用它把"主名"与"扩展名"分离: 键盘只预填主名(隐藏扩展名), 提交时再把"原"扩展名补回,
//   用户全程只改名字、无需关心扩展名, 也不会因漏打扩展名而丢类型/从列表消失, 更不会被凭空追加 .txt 之类后缀。
std::pair<std::string, std::string> splitBaseExt(const std::string& name) {
  const size_t dot = name.rfind('.');
  if (dot == std::string::npos || dot == 0) return {name, ""};
  return {name.substr(0, dot), name.substr(dot)};
}
}  // namespace

// =====================================================================
// [2026-10-24] 延迟扫描基础设施(无缓存版本)
// ---------------------------------------------------------------------
// 【为什么需要】实测打开 SD 卡文件夹时, onEnter 内同步做 loadFiles()(openNextFile 循环枚举 + sortFileList)
//   外加 sdUsedBytes()(freeClusterCount 全扫 FAT 表), 会把"进入那一帧"阻塞约 1854ms, 用户感知为"打开很慢/卡死"。
//   用户要求: 打开时先呈现(或先显示加载中), 真正的内容枚举推迟到进入之后再做。
//
// 【做法 — 不缓存, 永远新鲜】
//   • onEnter / 导航只调 requestLoadFiles(): 置 loading_=true + pendingScan_=true, 立即刷一帧"加载中",
//     真正的 openNextFile 枚举留给 loop() 里的 doScan 执行, 不在 onEnter 阻塞。
//   • doScan(): 在 loop() 内同步枚举当前目录 + 算剩余空间, 解除 loading_, 重绘。
//   • 不维护目录缓存: 每次进入/切换都重新枚举 SD, 外部改动(PhonePush/PC/云同步)后打开永远显示最新内容。
//     (早先版本用 gDirCache 缓存目录结构以加速重开, 但会带来"SD 被外部改动后显示旧数据"的一致性问题, 已按用户要求移除。)
// =====================================================================

void FileBrowserActivity::loadFiles() {
  files.clear();

  auto root = Storage.open(basepath.c_str());
  if (!root || !root.isDirectory()) {
    return;
  }

  root.rewindDirectory();

  if (!fileNameBuffer) {
    LOG_ERR("FileBrowser", "fileNameBuffer not allocated");
    root.close();
    return;
  }

  for (auto file = root.openNextFile(); file; file = root.openNextFile()) {
    file.getName(fileNameBuffer.get(), NAME_BUFFER_SIZE);
    // 过滤隐藏文件与系统目录。
    //   [2026-09-12] 额外过滤 macOS 在 FAT/exFAT 上生成的 AppleDouble 文件(形如 "._xxx"):
    //   这类文件 getFileName() 会把主名解成空串, 导致列表出现"空白 + 扩展名"的幽灵条目。
    const bool isHidden = (fileNameBuffer[0] == '.');
    const bool isMacAppleDouble = (fileNameBuffer[0] == '.' && fileNameBuffer[1] == '_');
    if ((!SETTINGS.showHiddenFiles && isHidden) || isMacAppleDouble ||
        strcmp(fileNameBuffer.get(), "System Volume Information") == 0) {
      continue;
    }

    if (file.isDirectory()) {
      files.emplace_back(std::string(fileNameBuffer.get()) + "/");
    } else {
      std::string_view filename{fileNameBuffer.get()};
      if (mode == Mode::PickFirmware) {
        // Firmware picker: only show .bin files.
        if (FsHelpers::checkFileExtension(filename, ".bin")) {
          files.emplace_back(filename);
        }
      } else if (mode == Mode::PickFolder) {
        // 文件夹选择器: 只列目录(上面的 isDirectory 分支已加入), 文件一律忽略 ——
        // 用户不能把条目移进一个文件, 故这里不把文件加入列表。
      } else if (FsHelpers::hasEpubExtension(filename) || FsHelpers::hasXtcExtension(filename) ||
                 FsHelpers::hasTxtExtension(filename) || FsHelpers::hasMarkdownExtension(filename) ||
                 FsHelpers::hasBmpExtension(filename) ||
                 FsHelpers::hasPngExtension(filename) || FsHelpers::hasJpgExtension(filename) ||
                 FsHelpers::hasCpfontExtension(filename) || FsHelpers::hasFontBundleExtension(filename)) {
        // [2026-09-27 用户要求] .mobi 不再列入文件浏览器(已从上面的白名单移除);
        // [2026-10-17 用户要求] .pdf 同样不再列入 SD 卡文件浏览器(已从上面的白名单移除):
        //   PDF 走独立 PdfReaderActivity, 用户不想在列表里看到 .pdf 条目; 其它入口(CMD:PDF 直接打开 /
        //   最近阅读 RecentBooksStore / 云端 PhonePush 下载 / 关机封面 SleepActivity)仍可打开 PDF, 仅本列表不展示。
        //   其它入口(最近阅读/云端等)仍可打开 mobi, 仅本列表不展示。
        // 注(2026-09-08 更新 2026-09-23): 云端书籍的 id 标记文件 `bookId_<id>` 无扩展名, 不命中任何
        //   hasXxxExtension, 天然被白名单过滤 -> 不显示(用户要求: /Cloud/Book/xxx/ 内的
        //   bookId_123 这类内部标记一律不进列表)。标记文件本身仍留在 SD 卡上,
        //   由 PhonePushActivity::findBookIdMarkerLocal 读文件系统枚举, 用于删除云端记录(不依赖浏览列表);
        //   上报阅读进度用的 book_id 现改走 FeatureCode::computeFileFeatureCode(内容特征码), 同样不依赖浏览列表。
        //   png/jpg 选中后走 ReaderActivity -> onGoToImageViewer 打开图片查看器。
        //   [2026-11-23] .cpfont(单字号)/.font(多字号 bundle)字体文件列入白名单:
        //   选中不走阅读器, 短按 = 导入并切换字体(见 activateSelected 的字体分派);
        //   没有这条白名单, 字体文件在列表里根本不可见, "点击切换字体"无从触发。
        files.emplace_back(filename);
      }
    }
  }
  root.close();
  FsHelpers::sortFileList(files);
}

// [2026-10-24] 延迟扫描入口(无缓存): 进入/切换文件夹时由 onEnter 与各导航分支调用, 绝不在此同步枚举 SD。
//   直接置 loading_=true + pendingScan_=true, 立即刷一帧"加载中"(STR_LOADING), 真正的 openNextFile 枚举
//   留给 loop() 里的 doScan 执行, 不在 onEnter 阻塞(实测 1854ms 的卡顿消失)。
//   每次都重新枚举 SD —— 外部改动(PhonePush/PC/云同步)后打开永远显示最新内容, 不存在缓存陈旧问题。
void FileBrowserActivity::requestLoadFiles() {
  // 不查缓存: 一律走延迟扫描, 保证内容新鲜。
  loading_ = true;
  pendingScan_ = true;
  // 作用: resetListViewport() —— 列表内容即将重建, 旧视口页首项基于旧文件数, 可能越界
  //   导致新列表画成空白页; 同时清掉 anchor, 防止"新目录选中项恰好等于旧 anchor"复活旧视口。
  resetListViewport();
  requestUpdate(true);  // 立即刷一帧"加载中", 避免进入即黑屏/无反馈卡死
}

// [2026-10-24] 真正执行 SD 目录枚举(同步, 约 1.x s), 由 loop() 在 pendingScan_ 置位时调用。
//   loadFiles() 内部: Storage.open(basepath) + openNextFile 循环枚举 + getName + 白名单过滤 + sortFileList, 填 this->files;
//   无缓存: 每次进入/切换都重新枚举, 永远呈现最新内容。
//   不显示 SD 卡剩余空间(用户决定不展示), 故不调 sdUsedBytes()(freeClusterCount 全扫 FAT) —— 进入/扫描路径上彻底无 FAT 全扫。
void FileBrowserActivity::doScan() {
  loadFiles();  // 填 this->files(同步 SD 枚举)

  loading_ = false;
  pendingScan_ = false;
  applyPostScanSelect();  // 扫描完成后定位选中项(导航/改名/移动后置位的 postScanSelect_)
  requestUpdate();
}

// [2026-10-24] 扫描完成后把 selectorIndex 定位到 postScanSelect_ 指定的条目(导航回上层目录/改名/移动后需要),
//   找不到则回退到合法范围。PickFolder 模式第 0 行为"选择当前文件夹"伪条目, 显示索引需 +1。
void FileBrowserActivity::applyPostScanSelect() {
  if (!postScanSelect_.empty()) {
    size_t idx = findEntry(postScanSelect_);
    if (idx != std::string::npos) {
      if (mode == Mode::PickFolder) idx += 1;  // 伪条目占位
      selectorIndex = idx;
    }
    postScanSelect_.clear();
  }
  // 兜底: 无论如何把 selectorIndex 夹到合法范围, 防止越界访问 files[]。
  if (files.empty()) {
    selectorIndex = 0;
  } else if (selectorIndex >= files.size()) {
    selectorIndex = files.size() - 1;
  }
}

void FileBrowserActivity::onEnter() {
  Activity::onEnter();

  fileNameBuffer = makeUniqueNoThrow<char[]>(NAME_BUFFER_SIZE);
  if (!fileNameBuffer) {
    LOG_ERR("FileBrowser", "malloc failed for name buffer");
    return;
  }

  selectorIndex = 0;
  // [2026-10-24] 重置延迟扫描状态, 避免上一次进入残留的 pending/选中项串到本次。
  loading_ = false;
  pendingScan_ = false;
  postScanSelect_.clear();

  // If Confirm was held while this activity opened (typical when launched from a menu), ignore
  // its release — otherwise we'd immediately auto-open whatever is at index 0.
  lockNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);

  auto root = Storage.open(basepath.c_str());
  if (!root) {
    basepath = "/";
    requestLoadFiles();  // [2026-10-24] 延迟扫描: 缓存命中瞬时呈现, 未命中显示"加载中"后由 loop() 扫描
  } else if (!root.isDirectory()) {
    lockLongPressBack = mappedInput.isPressed(MappedInputManager::Button::Back);

    const std::string oldPath = basepath;
    basepath = FsHelpers::extractFolderPath(basepath);

    // [2026-10-24] 记下要选中的文件名, 待扫描完成后(缓存未命中时)由 applyPostScanSelect 定位,
    //   缓存命中时 requestLoadFiles 内也会立即定位。
    const auto pos = oldPath.find_last_of('/');
    postScanSelect_ = oldPath.substr(pos + 1);
    requestLoadFiles();
  } else {
    requestLoadFiles();  // [2026-10-24] 延迟扫描
  }

  // [2026-09-22 改版] 原 onEnter 内的同步 freeClusterCount() 全扫 FAT 是"进入卡顿"主因之一, 已彻底移除 SD 剩余空间显示(不再调 sdUsedBytes),
  //   目录枚举也延迟到 loop() 的 doScan() 执行, 进入帧不再阻塞。

  // [2026-12-01 方案B] SD 浏览页专用截断缓存: 进入时开启(懒分配 12 槽, 过 largest>=12KB 堆闸门,
  //   不过闸则本次会话静默关闭只慢不崩)。放在 onEnter 末尾: 上方任意早退路径都不会误开缓存。
  renderer.setTruncCacheEnabled(true);
}

void FileBrowserActivity::onExit() {
  Activity::onExit();
  // [2026-12-01 方案B] 离开 SD 浏览页: 整块释放截断缓存(槽内字符串析构, 堆占用归零),
  //   不把几 KB 小块带出本页。与缓存查/写共用互斥量, 在途渲染并发安全。
  renderer.setTruncCacheEnabled(false);
  files.clear();
  fileNameBuffer.reset();
}

// To avoid traversing directories twice (once for cache clearing, once for deletion),
// we do both in one pass here, instead of using Storage.removeDir
bool FileBrowserActivity::removeDirFile(const std::string& fullPath) {
  auto file = Storage.open(fullPath.c_str());
  if (!file) {
    LOG_ERR("FileBrowser", "Failed to open for metadata clearing: %s", fullPath.c_str());
    return false;
  }

  if (!file.isDirectory()) {
    file.close();
    clearBookCache(fullPath);
    return Storage.remove(fullPath.c_str());
  }
  file.close();

  if (!fileNameBuffer) {
    LOG_ERR("FileBrowser", "fileNameBuffer not allocated");
    return false;
  }

  // Stack of (dirPath, postOrder): postOrder=true means rmdir this path after children are processed.
  std::vector<std::pair<std::string, bool>> stack;
  stack.reserve(16);
  stack.push_back({fullPath, false});

  while (!stack.empty()) {
    auto [currentPath, postOrder] = std::move(stack.back());
    stack.pop_back();

    if (postOrder) {
      if (!Storage.rmdir(currentPath.c_str())) {
        LOG_ERR("FileBrowser", "Failed to rmdir: %s", currentPath.c_str());
        return false;
      }
      continue;
    }

    auto dir = Storage.open(currentPath.c_str());
    if (!dir) {
      LOG_ERR("FileBrowser", "Failed to open dir: %s", currentPath.c_str());
      return false;
    }
    if (!dir.isDirectory()) {
      LOG_ERR("FileBrowser", "Not a directory: %s", currentPath.c_str());
      return false;
    }

    // Push this dir for post-order rmdir (after all children are processed).
    stack.push_back({currentPath, true});

    dir.rewindDirectory();
    for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
      entry.getName(fileNameBuffer.get(), NAME_BUFFER_SIZE);
      if (strcmp(fileNameBuffer.get(), ".") == 0 || strcmp(fileNameBuffer.get(), "..") == 0) {
        continue;
      }
      std::string entryPath = currentPath;
      if (entryPath.back() != '/') {
        entryPath += "/";
      }
      entryPath += fileNameBuffer.get();

      const bool isDir = entry.isDirectory();
      entry.close();

      if (isDir) {
        stack.push_back({std::move(entryPath), false});
      } else {
        clearBookCache(entryPath);
        if (!Storage.remove(entryPath.c_str())) {
          LOG_ERR("FileBrowser", "Failed to remove file: %s", entryPath.c_str());
          return false;
        }
      }
    }
  }

  return true;
}

// =====================================================================
// 文件操作菜单(短按 Confirm 弹出)
// =====================================================================

// 【作用】对选中文件弹出操作菜单。
//        菜单项依文件类型而定:
//          图片(png/jpg/jpeg/bmp) -> [Open, Set Power-off Wallpaper, Delete]  (3 项)
//          其它文件               -> [Open, Delete]                            (2 项)
// 【入参】fullPath —— 文件的 SD 卡绝对路径(如 "/books/foo.epub"), 菜单动作都作用于它;
//        entry     —— 列表里的显示名(含扩展名, 不含路径), 用于删除确认弹窗的文案。
// 【返回值】无。
void FileBrowserActivity::openFileMenu(const std::string& fullPath, const std::string& entry) {
  // 作用: 判断条目类型。目录没有"打开/设为壁纸", 只有"进入/重命名/移动/删除/取消";
  //       图片文件额外有"设为关机壁纸"。据此用 computeMenuIndex 算出各项索引并构造菜单项数组。
  //       注: SleepActivity 侧解码能力: png/jpg 走 CoverImage::decodeTo1bppFromFile(按 magic 嗅探),
  //       bmp 走 Bitmap 解析, 两条路径都在 renderPowerOffWallpaper 里做了分支, 故三种扩展名都收。
  const bool isFolder = !entry.empty() && entry.back() == '/';
  const bool isImage = !isFolder && (FsHelpers::hasPngExtension(entry) || FsHelpers::hasJpgExtension(entry) ||
                       FsHelpers::hasBmpExtension(entry));
  // .cpfont(单字号散装)与 .font(多字号 bundle)都视为字体文件, 短按 = 导入并切换。
  const bool isFont = !isFolder && (FsHelpers::hasCpfontExtension(entry) || FsHelpers::hasFontBundleExtension(entry));

  menuFilePath = fullPath;
  menuEntry = entry;
  menuHasWallpaperOption = isImage;
  menuIsFolder = isFolder;
  menuIsFont = isFont;
  fileMenuActive = true;

  // 与 handleFileMenuSelection 用同一套 computeMenuIndex 映射, 保证"构造顺序"与"解析顺序"完全一致。
  // 作用: tr(id) 宏展开为 I18n::getInstance().get(StrId::id), 返回 const char*。
  //       OptionPopup::show 要求 const char* options[], 故每项(含标题)都须用 tr() 包一层,
  //       不能直接填裸枚举值(enum class 作用域外不可见, 且类型也不匹配)。
  //       字体文件无"打开", 首项是"导入字体"; 图片文件在打开之后多一项"设为关机壁纸"。
  const MenuIndex m = computeMenuIndex(isFolder, isImage, isFont);
  const char* options[6];
  int n = 0;
  if (isFont) {
    options[n++] = tr(STR_IMPORT_FONT);                          // 0: 切换字体(原地激活, 文案键沿用旧名)
  } else {
    options[n++] = tr(STR_OPEN);                                 // 0: 文件=打开 / 目录=进入
    if (m.wallpaper >= 0) options[n++] = tr(STR_SET_POWER_OFF_WALLPAPER);  // 仅图片文件有
  }
  options[n++] = tr(STR_RENAME);                                 // 重命名
  options[n++] = tr(STR_MOVE_TO);                                // 移动到
  options[n++] = tr(STR_DELETE);                                 // 删除
  options[n++] = tr(STR_CANCEL);                                 // 取消(等价于 Back 关闭菜单)
  // 作用: OptionPopup::show(const char* 标题, const char* options[], 数量, 初始索引, 选中回调) —— 菜单项按 options 顺序排布,
  //       选中某项时把其 0-based 索引交回 handleFileMenuSelection 解析。cancel 永远是末项。
  //       tr() 是文本宏(StrId::##id), 三元不能把变量传进去, 故两个分支分别用 tr()。
  const char* title = isFolder ? tr(STR_FOLDER_ACTIONS) : tr(STR_FILE_ACTIONS);
  fileMenuPopup.show(title, options, n, 0,
                     [this](int idx) { handleFileMenuSelection(idx); });
  requestUpdate();
}

// 【作用】执行文件菜单选中项。索引映射:
//          idx 0        = 打开文件(onSelectBook, 与菜单出现前的短按行为一致);
//          图片且 idx 1 = 设为关机壁纸(路径写入 NVS, 供 SleepActivity 的 Custom 分支读取);
//          其它(最后项) = 删除([2026-09-17 用户要求] 选中"删除"后先弹"是否删除 <名称>?"确认框,
//                             确认(Cancel=默认/Confirm)才真正删; 长按删除入口已移除,
//                             删除唯一路径为"菜单 -> Delete -> 确认框确认")。
// 【入参】idx —— 菜单内选中项的 0-based 索引。
// 【返回值】无。
void FileBrowserActivity::handleFileMenuSelection(int idx) {
  if (!fileMenuActive) return;
  fileMenuActive = false;

  const std::string fullPath = std::move(menuFilePath);
  const std::string entry = std::move(menuEntry);
  const bool isFolder = menuIsFolder;
  const bool hasWallpaperOpt = menuHasWallpaperOption;
  const bool isFont = menuIsFont;
  menuFilePath.clear();
  menuEntry.clear();
  menuIsFolder = false;
  menuIsFont = false;

  // 菜单关闭后按钮仍可能被按住, 吞掉这次释放, 避免返回列表后立刻又触发一次打开。
  lockNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);
  lockLongPressBack = mappedInput.isPressed(MappedInputManager::Button::Back);

  // 与 openFileMenu 用同一套索引映射解析选中项, 保证"构造顺序"与"解析顺序"完全一致。
  const MenuIndex m = computeMenuIndex(isFolder, hasWallpaperOpt, isFont);

  if (idx == m.cancel) {
    // --- 取消: 等价于 Back 关闭菜单, 仅重绘列表 ---
    requestUpdate();
    return;
  }

  if (isFont && idx == m.importFont) {
    // --- 导入字体(.cpfont 单字号 / .font 多字号 bundle) ---
    importFont(fullPath, entry);
    return;
  }

  if (idx == m.open) {
    // --- 打开 / 进入 ---
    if (basepath.back() != '/') basepath += "/";
    if (isFolder) {
      // 目录: 进入该子目录(与"菜单出现前的短按直接进入"行为一致, 只是改由菜单首项目触发)。
      basepath += entry.substr(0, entry.length() - 1);
      selectorIndex = 0;
      requestLoadFiles();  // [2026-10-24] 延迟扫描: 子目录可能已缓存则瞬时进入, 否则显示"加载中"后扫描
      } else {
        // [2026-09-23 修正] 改 pushReader→goToReader(..., origin=FileBrowser): 不把文件浏览器常驻栈(大书会 OOM 重启),
        //   改为标记来源; 阅读器短按 Back 时由 handleBackNavigation 经 goToFileBrowser(path) 重建本界面并定位目录选中本文件。
        activityManager.goToReader(basepath + entry, /*allowFastInitialRefresh=*/false, ReaderOrigin::FileBrowser);
      }
    return;
  }

  if (hasWallpaperOpt && idx == m.wallpaper) {
    // --- 设置为关机壁纸 ---
    // [2026-10-14] 大小拦截: 图片 >1M 不支持设为关机壁纸, 直接提示并放弃设置(与 ImageViewer 弹框同款阈值/文案)。
    //   阈值 1 MiB = 1024*1024 字节。
    uint64_t fileSz = 0;
    {
      // 作用: Storage.openFileForRead("FB", path, f) -> bool, 只读打开; f.fileSize64() 取字节数。
      HalFile f;
      if (Storage.openFileForRead("FB", fullPath.c_str(), f)) {
        fileSz = f.fileSize64();
        f.close();
      }
    }
    if (fileSz > 1024ULL * 1024) {
      GUI.drawPopup(renderer, tr(STR_WALLPAPER_TOO_LARGE));
      requestUpdate(true);
      return;
    }
    // 作用: NvsStore::setPowerOffWallpaperPath(path) 把图片绝对路径写入 NVS(poffwp 键),
    //       断电不丢; SleepActivity 的 Custom 分支启动时读它并显示。
    NvsStore::instance().setPowerOffWallpaperPath(fullPath);
    // [2026-12-02] 设壁纸成功即自动切 Custom: 设置菜单已隐藏 Power-off Screen 手动切换入口,
    //   行为二态化 —— 设过一次壁纸就一直走壁纸模式, 不用用户再去设置里手动切 Custom。
    //   同步写 RAM + NVS, 与 SleepActivity 渲染开关(SETTINGS.powerOffScreen)及 Web API 口径一致。
    SETTINGS.powerOffScreen = CrossPointSettings::POWER_OFF_CUSTOM;
    NvsStore::instance().setPowerOffScreen(CrossPointSettings::POWER_OFF_CUSTOM);
    GUI.drawPopup(renderer, tr(STR_SET_POWER_OFF_WALLPAPER));
    requestUpdate(true);
    return;
  }

  if (idx == m.rename) {
    // --- 重命名: 拉起键盘输入新名 ---
    renameEntry(fullPath, entry);
    return;
  }

  if (idx == m.move) {
    // --- 移动到: 拉起文件夹选择器选目标目录 ---
    moveEntry(fullPath, entry);
    return;
  }

  if (idx == m.del) {
    // [2026-09-17] 用户要求: 选中"删除"后先弹确认框"是否删除 <名称>?", 确认后才真正删。
    //   覆盖式 OptionPopup(与设置页同款), 保留文件列表背景; 默认高亮 Cancel(idx=0) 防误删。
    //   确认(idx=1)→ performDelete(pendingDeletePath_); 取消(idx=0)→ 弹框自动关闭, 留在列表不删。
    std::string displayName = entry;
    if (!displayName.empty() && displayName.back() == '/') displayName.pop_back();  // 目录去末尾 '/'
    pendingDeletePath_ = fullPath;
    const char* opts[] = {tr(STR_CANCEL), tr(STR_CONFIRM)};          // [取消, 确认]
    std::string heading = std::string(tr(STR_DELETE)) + " " + displayName + "?";  // "Delete <name>?"
    deleteConfirmPopup.show(heading.c_str(), opts, 2, /*currentIndex=*/0,
                            [this](int idx2) {
                              if (idx2 == 1) {  // Confirm -> 真正执行删除
                                performDelete(pendingDeletePath_);
                              }
                              // idx==0 Cancel -> 弹框自动关闭, 留在列表, 不删
                              requestUpdate();
                            });
    requestUpdate();
    return;
  }

  requestUpdate();  // 兜底: 未识别索引只重绘
}

// 【作用】执行"切换字体"菜单项 —— [2026-11-23 原地激活, 用户拍板] 不拷贝!
//   把点击的 .font/.cpfont 文件解析出家族名, 与其 SD 绝对路径成对写入 SETTINGS 并落盘 NVS,
//   弹"字体已切换"提示(作为最后一帧)后 silentRestart(true) 静默重启; 重启后
//   SdCardFontSystem::begin() 先 discover() 再 injectFamilyFromPath() 把该文件以虚拟家族
//   注入注册表, 随后 loadFamily/loadBundle 直接从原路径加载 —— 字体文件留在 SD 任意目录
//   均可, 无需进 /fonts 受管目录。与旧"拷入 /.fonts 再 markRegistryDirty"方案相比:
//   零拷贝(点 16MB 的 .font 不再卡 18 秒)、零重复占用 SD 空间。
// 【入参】fullPath —— 选中的字体文件 SD 绝对路径; entry —— 列表显示名(解析家族名用)。
// 【返回值】无。成功路径以 silentRestart 结束不再返回; 失败只弹提示留在列表。
// 【自愈】激活后文件被删: 开机注入失败 → findFamily 找不到 → clearSdFontFamily() 成对清
//   名字+路径, 回落自动选家族, 不会"诈尸"。
void FileBrowserActivity::importFont(const std::string& fullPath, const std::string& entry) {
  // ── 1. 从文件显示名解析家族名 ──────────────────────────────────────
  //   .font   → 主干即家族名(<Family>.font, 与 make_cpfont_bundle.py/FontInstaller 命名一致);
  //   .cpfont → <Family>_<size>.cpfont, 剥扩展名后再剥末尾 "_<纯数字>"(与注册表 parseFilename
  //             同规则; 剥不出合法 <Family>_<size> 视为家族名无效)。
  //   注意 ".cpfont" 也以 "font" 结尾但末 5 字符是 "pfont" ≠ ".font", 后缀判断安全。
  std::string family;
  bool isBundle = false;
  if (entry.size() > 5 && entry.compare(entry.size() - 5, 5, ".font") == 0) {
    isBundle = true;
    family = entry.substr(0, entry.size() - 5);
  } else if (entry.size() > 7 && entry.compare(entry.size() - 7, 7, ".cpfont") == 0) {
    family = entry.substr(0, entry.size() - 7);
    const size_t us = family.rfind('_');
    bool hasSizeSuffix = (us != std::string::npos && us + 1 < family.size());
    if (hasSizeSuffix) {
      for (size_t i = us + 1; i < family.size(); ++i) {
        if (family[i] < '0' || family[i] > '9') { hasSizeSuffix = false; break; }
      }
    }
    if (!hasSizeSuffix) family.clear();
    else family.resize(us);
  }

  // ── 2. 激活前校验: 家族名合法 / 名字与路径长度放得下设置字段 / 文件魔数 ──
  //   长度守卫: 名字截断会与注册表名失配 → 开机加载失败清设置; 路径截断则注入的虚拟家族
  //   指向不存在的文件, 同样自愈清设置 —— 都不如在这里直接拒绝并提示。
  FontInstaller installer(sdFontSystem.registry());
  bool ok = !family.empty() && FontInstaller::isValidFamilyName(family.c_str()) &&
            family.size() < sizeof(SETTINGS.sdFontFamilyName) &&
            fullPath.size() < sizeof(SETTINGS.sdFontFamilyPath);
  if (ok) {
    // 只读文件头校验魔数(.font: CPBUNDLE+version+sizeCount; .cpfont: CPFONT), 不拷贝不卡顿。
    ok = isBundle ? installer.validateFontBundleFile(fullPath.c_str())
                  : installer.validateCpfontFile(fullPath.c_str());
  }
  if (!ok) {
    GUI.drawPopup(renderer, tr(STR_FONT_INSTALL_FAILED));
    requestUpdate(true);
    LOG_ERR("FileBrowser", "Font activation failed (name/magic/length): %s", fullPath.c_str());
    return;
  }

  // ── 3. 名字 + 绝对路径成对写入设置并落盘 NVS ──
  snprintf(SETTINGS.sdFontFamilyName, sizeof(SETTINGS.sdFontFamilyName), "%s", family.c_str());
  snprintf(SETTINGS.sdFontFamilyPath, sizeof(SETTINGS.sdFontFamilyPath), "%s", fullPath.c_str());
  // [2026-11-23 我的字体登记表] 激活即登记(upsert+LRU), 供 设置→我的字体 列表页展示/一键切换
  SETTINGS.recordSdFontHistory(family.c_str(), fullPath.c_str());
  SETTINGS.saveToFile();
  LOG_INF("FileBrowser", "Font activated in place: '%s' @ %s (silent restart)", family.c_str(),
          fullPath.c_str());

  // ── 4. 提示作为最后一帧 → 静默重启; 重启后 begin() 按记录路径注入并加载 ──
  //   skipBlackFlash=true 与 SettingsActivity 静默重启分支一致: 提示气泡保持到重启完成。
  std::string msg = std::string(tr(STR_FONT_SWITCHED)) + " " + family;
  GUI.drawPopup(renderer, msg.c_str());
  requestUpdate(true);
  silentRestart(/*skipBlackFlash=*/true);
}

// 【作用】执行真正的删除并刷新列表(不含任何确认交互, 选中即删)。
//   [2026-08-29] 长按删除入口已移除, 本函数现在**只**被"文件菜单 -> Delete"调用。
//   (原先有两条路径: 菜单直接删 / 长按弹确认后删; 长按移除后 confirmAndDelete 一并删除。)
// 【入参】fullPath —— 待删除文件/目录的绝对路径。
// 【返回值】无。
void FileBrowserActivity::performDelete(const std::string& fullPath) {
  LOG_INF("FileBrowser", "Attempting to delete: %s", fullPath.c_str());
  const bool removed = removeDirFile(fullPath);
  LOG_INF("FileBrowser", "removeDirFile -> %s for: %s", removed ? "OK" : "FAILED", fullPath.c_str());

  // [2026-10-24] 目录已变: 无缓存, 直接走延迟扫描(显示"加载中" → loop() 里 doScan 重新枚举)。
  //   选中项由 doScan 内的 applyPostScanSelect 夹到合法范围, 无需在此手动 clamp。
  requestLoadFiles();

  if (!removed) {
    LOG_ERR("FileBrowser", "Failed to delete: %s", fullPath.c_str());
  } else {
    LOG_DBG("FileBrowser", "Deleted successfully");
  }
}

void FileBrowserActivity::renameEntry(const std::string& fullPath, const std::string& entry) {
  // 作用: 从 entry 取出当前显示名(目录去掉末尾 '/'), 作为键盘预填文本; 然后拉起 KeyboardEntryActivity
  //       让用户输入新名。回调里捕获 sourcePath 与 isFolder, 等键盘 finish 后调 handleRenameResult。
  //       注: 用 startActivityForResult(而非 replaceActivity)保证本 FileBrowser 作为父活动被压栈保留,
  //       键盘返回后其父活动实例仍在, 直接拿到结果继续处理。
  // 作用: 取出当前显示名; 目录去掉末尾 '/', 文件则只取"主名"(splitBaseExt 把扩展名剥掉),
  //       键盘预填的仅为主名 —— 用户修改时看不到扩展名、也无需输入扩展名(handleRenameResult 会自动补回原扩展名)。
  //       这样无论用户怎么改名字, 文件的真实类型(扩展名)都不会被破坏, 改名后仍能命中列表白名单、文件夹照常可进入。
  std::string currentName = entry;
  const bool isFolder = !currentName.empty() && currentName.back() == '/';
  if (isFolder) {
    currentName.pop_back();  // 目录: 去掉末尾 '/', 让用户只改目录名本身(目录无扩展名概念)
  } else {
    currentName = splitBaseExt(currentName).first;  // 文件: 只预填主名, 隐藏扩展名
  }

  // 作用: KeyboardEntryActivity(renderer, mappedInput, 标题, 预填文本, 最大长度=0 不限, InputType::Text)
  //       拉起全键盘文本输入活动; 返回时经 ActivityResult 携带 KeyboardResult{text}(取消则 isCancelled=true)。
  startActivityForResult(
      std::make_unique<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_RENAME), currentName, 0,
                                              InputType::Text),
      [this, fullPath, isFolder](const ActivityResult& result) {
        if (result.isCancelled) {
          requestUpdate();  // 取消: 仅重绘列表, 不做任何改动
          return;
        }
        const std::string newName = std::get<KeyboardResult>(result.data).text;
        handleRenameResult(fullPath, isFolder, newName);
      });
}

void FileBrowserActivity::handleRenameResult(const std::string& sourcePath, bool isFolder,
                                             const std::string& newName) {
  // 作用: 校验新名合法性 → 计算父目录与新绝对路径 → 查重 → Storage.rename → 刷新并重新高亮。
  // 校验 1: 空名不允许(等于没改, 且 FAT 不允许空名)。
  // 校验 2: 含 '/' 不允许 —— 重命名应停留在同一目录, 含 '/' 会变成"移动"语义, 这里明确禁止以免意外越界。
  if (newName.empty() || newName.find('/') != std::string::npos) {
    LOG_ERR("FileBrowser", "Rename rejected: empty or contains '/': \"%s\"", newName.c_str());
    GUI.drawPopup(renderer, tr(STR_INVALID_NAME));
    requestUpdate(true);
    return;
  }

  // 作用: splitDirBase(path) -> (parentDir, baseName)。sourcePath 形如 "/books/foo.epub" 或 "/books/dir/",
  //       先去掉末尾 '/' 再按最后一个 '/' 切分, 得到父目录与原名(原名的扩展名下面要用来补回)。
  const auto [parentDir, oldBase] = splitDirBase(sourcePath);

  // [2026-09-07 修] 键盘只预填"主名"(扩展名已在 renameEntry 里剥掉, 用户看不到也无需输入),
  //   故这里把"原"扩展名自动补回, 保证改名后文件的真实类型/扩展名完全不变 —— 不会再出现
  //   "改名后扩展名被改、列表白名单不命中导致文件消失"或"被错误追加 .txt 等后缀"的问题。
  //   文件夹无扩展名, 直接沿用用户输入(原样); 无扩展名的普通文件同样原样保留(不会凭空造出扩展名)。
  std::string finalName = newName;
  if (!isFolder) {
    const std::string originalExt = splitBaseExt(oldBase).second;  // 形如 ".epub" 或 ""
    if (!originalExt.empty()) {
      finalName += originalExt;  // 仅当原文件确有扩展名时才补回(补的是"原"扩展名, 不凭空造 .txt)
      LOG_INF("FileBrowser", "Rename: keep original extension %s -> \"%s\"", originalExt.c_str(),
              finalName.c_str());
    }
  }

  // 防护: 新名与原名相同(等于没改), 直接返回, 避免 Storage.rename 对自身重命名的未定义行为。
  //   注意比较用 oldBase(含原扩展名)而非 finalName, 因 finalName 可能只是用户敲的主名。
  if (finalName == oldBase) {
    requestUpdate();
    return;
  }

  // 拼接新的绝对路径。注意: 位于 SD 根目录时 splitDirBase 返回的父目录是**空串**, 必须补成 "/",
  //   否则会拼出相对路径 "MyBook.epub" —— 它依赖 VFS 当前工作目录解析, 行为不确定(可能改到别处去)。
  std::string newPath = parentDir;
  if (newPath.empty()) newPath = "/";
  if (newPath.back() != '/') newPath += "/";
  newPath += finalName;

  // 作用: Storage.exists(path) -> bool, 检查目标路径是否已存在; 同目录同名视为无变化, 也拒绝以免覆盖。
  if (Storage.exists(newPath.c_str())) {
    LOG_ERR("FileBrowser", "Rename rejected: target already exists: %s", newPath.c_str());
    GUI.drawPopup(renderer, tr(STR_NAME_ALREADY_USED));
    requestUpdate(true);
    return;
  }

  // 作用: Storage.rename(oldPath, newPath) -> bool, 同卷内改名/移动(文件与目录通用);
  //       失败(FAT 不允许跨设备、目标已存在等)返回 false, 仅记录日志不崩溃。
  const bool ok = Storage.rename(sourcePath.c_str(), newPath.c_str());
  LOG_INF("FileBrowser", "rename %s -> %s : %s", sourcePath.c_str(), newPath.c_str(),
          ok ? "OK" : "FAILED");
  if (!ok) {
    // 失败必须让用户看见: 否则界面只是"文件不见了", 无法判断是改名失败还是被过滤掉。
    GUI.drawPopup(renderer, tr(STR_RENAME_FAILED));
  }

  // [2026-10-24] 目录已变: 无缓存, 直接走延迟扫描; 扫描完成后由 applyPostScanSelect 重新高亮改名后的条目。
  std::string newEntry = finalName;
  if (isFolder) newEntry += '/';
  postScanSelect_ = newEntry;  // 扫描完成后定位到改名后的条目
  requestLoadFiles();
}

void FileBrowserActivity::moveEntry(const std::string& fullPath, const std::string& entry) {
  // 作用: 取出 baseName, 以【SD 根目录 "/"】为起始目录拉起 PickFolder 模式的 FileBrowserActivity(子活动)。
  //       PickFolder 只列目录、第 0 行固定为"选择当前文件夹", 用户可逐层下钻选目标; 选中后把目标目录
  //       经 ActivityResult{FilePathResult} 回传, 回调里调 handleMoveResult 执行真正的 Storage.rename。
  const auto [parentDir, baseName] = splitDirBase(fullPath);
  pendingMoveSource = fullPath;    // 源绝对路径(目录带 '/'), handleMoveResult 拼接目标用
  pendingMoveBaseName = baseName;  // 待移动的条目名(不含路径)

  // [2026-09-08 需求] 选择器起始目录固定为 SD 根目录 "/"。
  //   原实现从"源条目父目录"开始(如 /Cloud/Image), 而 PickFolder 模式只能下钻、不能上钻
  //   (第 0 行是"选择当前文件夹", Back = 取消), 文件便永远移不出当前子树。
  //   改从根目录出发, 任意目录(含外层)都可达; 若用户在根目录直接 Confirm,
  //   handleMoveResult 的防自移检查(target == source)会拦下"原地不动"的情况。
  //   (parentDir 仍由 splitDirBase 解出但不再使用; baseName 仍在用, 不触发未使用告警。)
  const std::string startDir = "/";

  // 作用: FileBrowserActivity(renderer, mappedInput, initialPath, Mode::PickFolder) 构造一个文件夹选择器;
  //       startActivityForResult 把它压栈, 本 FileBrowser 作为父活动保留, 等其 finish 拿结果。
  auto picker = std::make_unique<FileBrowserActivity>(renderer, mappedInput, startDir, Mode::PickFolder);
  startActivityForResult(std::move(picker), [this](const ActivityResult& result) {
    if (result.isCancelled) {
      requestUpdate();  // 取消选择: 不动源条目
      return;
    }
    const std::string destDir = std::get<FilePathResult>(result.data).path;
    handleMoveResult(destDir);
  });
}

void FileBrowserActivity::handleMoveResult(const std::string& destDir) {
  // 作用: 校验目标目录 → 拼接 target=destDir/baseName → 防自移/查重 → Storage.rename → 刷新。
  if (destDir.empty()) {
    requestUpdate();
    return;
  }
  const std::string source = pendingMoveSource;
  const std::string base = pendingMoveBaseName;

  // 拼接目标绝对路径, 确保 destDir 以 '/' 结尾。
  std::string target = destDir;
  if (target.back() != '/') target += '/';
  target += base;

  // 防护: 目标就是源本身(把条目移进它当前所在的目录 = 没有移动), 直接返回避免无意义的 rename。
  if (target == source) {
    requestUpdate();
    return;
  }

  // 防护: 把目录移进它自己或它的某个子目录(会形成环 / 设备忙), 直接拒绝。
  //       判定: source 是目录(末尾 '/')且 target 以 source 开头且更长。
  if (!source.empty() && source.back() == '/' && target.size() > source.size() &&
      target.compare(0, source.size(), source) == 0) {
    LOG_ERR("FileBrowser", "Move rejected: cannot move a folder into itself: %s", source.c_str());
    requestUpdate();
    return;
  }

  // 防护: 目标已存在同名条目, 拒绝以免覆盖。
  if (Storage.exists(target.c_str())) {
    LOG_ERR("FileBrowser", "Move rejected: destination already exists: %s", target.c_str());
    requestUpdate();
    return;
  }

  // 作用: Storage.rename(source, target) -> bool, 同卷移动(文件与目录通用)。
  const bool ok = Storage.rename(source.c_str(), target.c_str());
  LOG_INF("FileBrowser", "move %s -> %s : %s", source.c_str(), target.c_str(), ok ? "OK" : "FAILED");

  // [2026-10-24] 目录已变: 无缓存, 直接走延迟扫描; 选中项由 doScan 内 applyPostScanSelect 夹到合法范围。
  requestLoadFiles();
}

void FileBrowserActivity::loop() {
  // [2026-09-17] 删除确认弹框: 激活时独占输入(优先级高于文件菜单与列表导航), 处理选中/取消后 return。
  if (deleteConfirmPopup.handleInput(mappedInput, [this] { requestUpdate(); })) return;
  // [2026-11-23] 字体切换确认弹框: 同款独占输入处理(短按字体文件后弹出)。
  if (fontSwitchPopup.handleInput(mappedInput, [this] { requestUpdate(); })) return;

  // 文件操作菜单: 激活时独占输入(与项目里其它 OptionPopup 用法一致, 见 EpubReaderBookmarksActivity)。
  // 作用: fileMenuPopup.handleInput(input, requestUpdate) -> bool, 消费本轮输入并在选中/取消时
  //       触发 show() 里注册的回调; 返回 true 表示菜单已接管, 必须 return 让出本轮 loop。
  if (fileMenuPopup.handleInput(mappedInput, [this] { requestUpdate(); })) return;
  if (fileMenuActive) {
    // 菜单被 Back / 点击外部取消(回调未执行): 清状态并吞掉可能仍按住的键。
    fileMenuActive = false;
    lockNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);
    lockLongPressBack = mappedInput.isPressed(MappedInputManager::Button::Back);
    menuFilePath.clear();
    menuEntry.clear();
    requestUpdate();
    return;
  }

  // [2026-10-24] 延迟目录扫描派发: onEnter/导航只置 loading_/pendingScan_, 真正的 SD 枚举放到这里跑,
  //   不在"进入/切换"那一帧阻塞(实测消除 1854ms 卡顿)。doScan 跑完 files 已是最新, 故扫描后继续本帧输入处理
  //   (不 return), 以便 Back 等在扫描期间也能响应; 期间若 scanned 完成前用户按了键, 下一帧以最新 files 正常处理。
  if (pendingScan_) {
    doScan();
  }

  // Long press BACK (1s+) goes to root folder (Books mode only).
  // In firmware-pick mode we keep navigation simple: short Back = up dir / cancel.
  if (mode == Mode::Books && mappedInput.isPressed(MappedInputManager::Button::Back) &&
      mappedInput.getHeldTime() >= GO_HOME_MS && basepath != "/" && !lockLongPressBack) {
    basepath = "/";
    selectorIndex = 0;
    requestLoadFiles();  // [2026-10-24] 延迟扫描: 根目录可能已缓存则瞬时呈现, 否则显示"加载中"后扫描
    return;
  }

  if (lockLongPressBack && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    lockLongPressBack = false;
    return;
  }

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pathReserved = renderer.getLineHeight(UI_12_FONT_ID) + metrics.verticalSpacing;
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight =
      renderer.getScreenHeight() - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing - pathReserved;
  // 作用: 与 LyraTheme::drawList 的 rowHeightOverride=60 用【同一行高】算每页行数。
  //   旧版调 UITheme::getNumberOfItemsPerPage(...hasSubtitle=false...) 按默认 40px 得 14 行/页,
  //   绘制层却是 9 行/页(实机 log drawList prof: rows=9) —— turnListPage() 冻结的页首项是
  //   14 的倍数、主题按 9 分行, 环绕后就会画出错误页。两者的 contentHeight 也必须同源。
  const int pageItems = std::max(1, contentHeight / kFileBrowserRowHeight);

  // 列表条目数: 普通/固件模式 = files.size(); PickFolder 模式第 0 行固定为"选择当前文件夹"(伪条目),
  //   其后才是真实子目录, 故 +1。导航/触摸/选中判定统一用这个计数, 保证伪条目也能被点亮与激活。
  const int listItemCount = (mode == Mode::PickFolder) ? static_cast<int>(files.size()) + 1
                                                       : static_cast<int>(files.size());

  // [2026-09-20] 长按 Confirm(≥LONG_PRESS_MS)弹出文件操作菜单; 短按(释放沿)直接打开文件/进入文件夹。
  //   模式对齐 RecentBooksActivity / PhonePushActivity 的"短按打开、长按弹菜单"(firmware hold-to-act)。
  //   仅 Books(普通 SD 浏览)模式弹菜单: 选择器模式(PickFolder/PickFirmware)保持原导航行为(见下方 activateSelected)。
  if (longPressFired) {
    // 长按已触发菜单后, 在 Confirm 物理松开前一直吞掉输入, 避免释放沿又把文件打开。
    if (!mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
      longPressFired = false;
    }
    return;
  }
  if (mode == Mode::Books && static_cast<int>(selectorIndex) < listItemCount &&
      mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
      mappedInput.getHeldTime() >= LONG_PRESS_MS) {
    longPressFired = true;
    const std::string& entry = files[selectorIndex];
    openFileMenu(basepath + (basepath.back() == '/' ? "" : "/") + entry, entry);
    return;
  }

  auto activateSelected = [this, listItemCount] {
    if (lockNextConfirmRelease) {
      lockNextConfirmRelease = false;
      return;
    }
    if (static_cast<int>(selectorIndex) >= listItemCount) return;

    // 文件夹选择器(PickFolder): 第 0 行固定为"选择当前文件夹"(basepath 自身),
    //   其余行是子目录; 选中子目录则进入继续下钻, 选中第 0 行则把当前目录回传父活动。
    if (mode == Mode::PickFolder) {
      if (selectorIndex == 0) {
        std::string path = basepath;
        if (!path.empty() && path.back() != '/') path += '/';
        ActivityResult res{FilePathResult{path}};
        res.isCancelled = false;
        setResult(std::move(res));
        finish();
        return;
      }
      // 真实子目录条目(显示索引 index>=1 对应 files[index-1]): 进入该子目录。
      const std::string& entry = files[selectorIndex - 1];
      if (basepath.back() != '/') basepath += "/";
      basepath += entry.substr(0, entry.length() - 1);
      selectorIndex = 0;  // 高亮"选择当前文件夹"
      requestLoadFiles();  // [2026-10-24] 延迟扫描
      return;
    }

    const std::string& entry = files[selectorIndex];
    bool isDirectory = (entry.back() == '/');

    // Firmware picker: select file -> return path; navigate into directories normally.
    if (mode == Mode::PickFirmware && !isDirectory) {
      std::string cleanBasePath = basepath;
      if (cleanBasePath.back() != '/') cleanBasePath += "/";
      ActivityResult res{FilePathResult{cleanBasePath + entry}};
      res.isCancelled = false;
      setResult(std::move(res));
      finish();
      return;
    }

    // [2026-09-20 需求] 短按 = 直接打开(文件→onSelectBook 路由到对应阅读器; 文件夹→进入子目录);
    //   长按 Confirm(≥LONG_PRESS_MS, 见 loop 顶部长按分支)才弹操作菜单(openFileMenu)。
    //   选择器模式(PickFolder/PickFirmware)保持原导航/选择行为(原 2026-09-08 的"文件夹弹菜单"仅 Books 模式)。
    {
      if (basepath.back() != '/') basepath += "/";

      if (isDirectory) {
        // 文件夹: 直接进入子目录(与菜单"Open(进入)"首项目、选择器模式行为一致)。
        basepath += entry.substr(0, entry.length() - 1);
        selectorIndex = 0;
        requestLoadFiles();  // [2026-10-24] 延迟扫描: 子目录可能已缓存则瞬时进入, 否则显示"加载中"后扫描
      } else {
        // [2026-11-23 字体一键切换] .cpfont/.font 不是书, 不能 goToReader(会按扩展名分派失败/崩溃)。
        //   [2026-11-23 用户要求] 短按 = 先弹"切换为此字体?"确认框, 确认后才导入(幂等)并立即切换;
        //   不再无提示直接切换。重命名/移动/删除等操作仍走长按菜单(openFileMenu 里的"导入字体"项同样会切换)。
        if (FsHelpers::hasCpfontExtension(entry) || FsHelpers::hasFontBundleExtension(entry)) {
          pendingFontSwitchPath_ = basepath + entry;
          pendingFontSwitchEntry_ = entry;
          const char* opts[] = {tr(STR_CANCEL), tr(STR_CONFIRM)};  // [取消, 确认], 默认高亮取消防误触
          fontSwitchPopup.show(tr(STR_FONT_SWITCH_CONFIRM), opts, 2, /*currentIndex=*/0,
                               [this](int idx2) {
                                 if (idx2 == 1) {  // Confirm -> 导入 + 切换
                                   importFont(pendingFontSwitchPath_, pendingFontSwitchEntry_);
                                 }
                                 // idx==0 Cancel -> 弹框自动关闭, 留在列表不切换
                                 requestUpdate();
                               });
          requestUpdate();
          return;
        }
        // 文件: 直接打开(与菜单"打开"首项目一致, 经 ReaderActivity 按扩展名分派)。
        // [2026-09-23 修正] 改 pushReader→goToReader(..., origin=FileBrowser): 不把文件浏览器常驻栈(大书会 OOM 重启),
        //   改为标记来源; 阅读器短按 Back 时由 handleBackNavigation 经 goToFileBrowser(path) 重建本界面并定位目录选中本文件。
      activityManager.goToReader(basepath + entry, /*allowFastInitialRefresh=*/false, ReaderOrigin::FileBrowser);
      }
    }
    return;
  };

  int touchSel = static_cast<int>(selectorIndex);
  // 作用: handleListTouch(..., rowStepOverride) —— 传真实行高 60, 触摸命中与绘制分页同口径。
  const auto listTouch = handleListTouch(touchSel, listItemCount, contentTop, contentHeight, false,
                                         kFileBrowserRowHeight);
  if (listTouch != ListTouchResult::None) {
    selectorIndex = static_cast<size_t>(touchSel);
    // 作用: resetListViewport() —— 手指点了哪一行, 视图就必须跟随那一行。
    resetListViewport();
    if (listTouch == ListTouchResult::Activated) activateSelected();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateSelected();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    // Short press: go up one directory, or go home if at root
    if (mappedInput.getHeldTime() < GO_HOME_MS) {
      if (basepath != "/") {
        const std::string oldPath = basepath;

        basepath.replace(basepath.find_last_of('/'), std::string::npos, "");
        if (basepath.empty()) basepath = "/";

        // [2026-10-24] 记下要选中的子目录名(回退后应高亮"刚离开的那个文件夹"),
        //   缓存命中时 requestLoadFiles 内立即定位, 未命中则 doScan 完成后由 applyPostScanSelect 定位。
        const auto pos = oldPath.find_last_of('/');
        postScanSelect_ = oldPath.substr(pos + 1) + "/";
        requestLoadFiles();  // [2026-10-24] 延迟扫描
      } else if (mode == Mode::PickFirmware || mode == Mode::PickFolder) {
        // 固件/文件夹选择器在根目录按 Back: 取消选择, 回传 isCancelled 给父活动。
        ActivityResult res;
        res.isCancelled = true;
        setResult(std::move(res));
        finish();
      } else {
        onGoHome();
      }
    }
  }

  int listSize = listItemCount;
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    // 作用: turnListPage() —— 只翻视口, selectedIndex 保持不变(滑动后原选中项不动)。
    turnListPage(static_cast<int>(selectorIndex), listSize, pageItems, true);
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    // 作用: turnListPage() —— 只翻视口, selectedIndex 保持不变(滑动后原选中项不动)。
    turnListPage(static_cast<int>(selectorIndex), listSize, pageItems, false);
    requestUpdate();
    return;
  }

  // [2026-11-14 修环绕不刷新] 按键导航(含 0 ↔ N-1 首尾环绕)后必须显式清掉滑动冻结的
  //   视口: 否则 listPageStartOverride() 会继续画旧页、且选中项不在旧页时不画选中框,
  //   帧缓冲与上一帧几乎一样 → 用户看到"按键了但页面没刷新, 再按一下才刷出来"。
  //   作用: resetListViewport() —— 置 listViewportStart_/Anchor_ = -1, 下一帧主题层按
  //   selectedIndex/pageItems*pageItems 推导页首项, 选中框必定落在当前页。
  buttonNavigator.onNextRelease([this, listSize] {
    selectorIndex = ButtonNavigator::nextIndex(static_cast<int>(selectorIndex), listSize);
    resetListViewport();
    requestUpdate();
  });

  buttonNavigator.onPreviousRelease([this, listSize] {
    selectorIndex = ButtonNavigator::previousIndex(static_cast<int>(selectorIndex), listSize);
    resetListViewport();
    requestUpdate();
  });

  buttonNavigator.onNextContinuous([this, listSize, pageItems] {
    selectorIndex = ButtonNavigator::nextPageIndex(static_cast<int>(selectorIndex), listSize, pageItems);
    resetListViewport();
    requestUpdate();
  });

  buttonNavigator.onPreviousContinuous([this, listSize, pageItems] {
    selectorIndex = ButtonNavigator::previousPageIndex(static_cast<int>(selectorIndex), listSize, pageItems);
    resetListViewport();
    requestUpdate();
  });
}

std::string getFileName(std::string filename) {
  if (filename.empty()) return "";
  if (filename.back() == '/') {
    filename.pop_back();
    // 目录名可能因 SD 卡异常读到空串(变成 "/"), 兜底显示避免整行空白。
    if (filename.empty()) {
      return "[unnamed]";
    }
    if (!UITheme::getInstance().getTheme().showsFileIcons()) {
      return "[" + filename + "]";
    }
    return filename;
  }
  const auto pos = filename.rfind('.');
  // 无扩展名: 返回完整文件名。
  // 以 '.' 开头的隐藏文件(如 ".hidden" / "._bouquet.png"): 不分割, 直接返回完整名,
  //   否则 substr(0, 0) 会得到空串, 列表出现"空白 + 扩展名"的幽灵条目。
  if (pos == std::string::npos || pos == 0) return filename;
  return filename.substr(0, pos);
}

std::string getFileExtension(const std::string& filename) {
  if (filename.empty()) return "";
  if (filename.back() == '/') {
    return "";  // 目录: 无扩展名
  }
  const auto pos = filename.rfind('.');
  // [2026-09-07 修] 无 '.' 时 rfind 返回 npos, substr(npos) 会抛 std::out_of_range,
  //   在 -fno-exceptions 构建下直接 abort()(打开含无扩展名条目的文件夹时崩溃, 见崩溃 backtrace)。
  //   无扩展名的条目(如 bookId_<id> 标记文件、无扩展名普通文件)必须返回 ""。
  // [2026-09-12] 以 '.' 开头的文件(隐藏文件 / AppleDouble)统一不显示扩展名,
  //   与 getFileName 的兜底显示保持一致。
  if (pos == std::string::npos || pos == 0) return "";
  return filename.substr(pos);
}

void FileBrowserActivity::drawFileBrowserContent() {
  // 【作用】画 FileBrowser 的主体内容(顶部 header / 文件列表 / 路径 / 底部按钮提示)到 frameBuffer。
  //   不调 clearScreen 也不调 displayBuffer —— 调用者负责这两件事。
  //   抽出来的原因: 菜单激活时 render() 会跳过"靠 frameBuffer 残留保持背景"的旧逻辑,
  //   改走"主动重画内容 + 画菜单 + FULL_REFRESH"路径, 需要复用同一段画内容代码。
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const auto& metrics = UITheme::getInstance().getMetrics();

  std::string folderName =
      (mode == Mode::PickFirmware)
          ? std::string(tr(STR_SELECT_FIRMWARE_FILE))
          : ((basepath == "/") ? std::string(tr(STR_SD_CARD)) : basepath.substr(basepath.rfind('/') + 1));
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, folderName.c_str());

  const int pathLineHeight = renderer.getLineHeight(UI_12_FONT_ID);
  const int pathReserved = pathLineHeight + metrics.verticalSpacing;
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight =
      pageHeight - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing - pathReserved;
  // PickFolder 模式: 第 0 行固定为"选择当前文件夹"伪条目; 即便真实子目录为空也要画出这一行。
  // [2026-10-24] 目录结构后台枚举中(首次打开/缓存未命中): 先画"加载中", 待 loop() 内 doScan 完成再呈列表。
  if (loading_) {
    renderer.drawCenteredText(UI_12_FONT_ID, contentTop + 20, tr(STR_LOADING));
  } else if ((mode == Mode::PickFolder) || !files.empty()) {
    // 列表条目数: PickFolder 比 files 多 1(伪条目); 其余模式等于 files.size()。
    const int listCount =
        (mode == Mode::PickFolder) ? static_cast<int>(files.size()) + 1 : static_cast<int>(files.size());
    // 把"显示索引"换算成 files 真实下标: PickFolder 伪条目(index==0)单独处理, 其余 index-1。
    auto realIndex = [this](int index) -> int { return (mode == Mode::PickFolder) ? index - 1 : index; };
    GUI.drawList(
        renderer, Rect{0, contentTop, pageWidth, contentHeight}, listCount, selectorIndex,
        [this, realIndex](int index) {
          // 第 0 行(仅 PickFolder): "✔ Select Folder: <当前目录名>", 提示按 Confirm 即选当前目录。
          if (mode == Mode::PickFolder && index == 0) {
            const std::string curName = (basepath == "/") ? std::string(tr(STR_SD_CARD))
                                                          : basepath.substr(basepath.rfind('/') + 1);
            return std::string("\xe2\x9c\x94 ") + tr(STR_SELECT_FOLDER) + ": " + curName;
          }
          return getFileName(files[realIndex(index)]);
        },
        nullptr,
        [this, realIndex](int index) {
          // 伪条目用目录图标(末尾 '/' 的任意路径都会得到 Folder 图标)。
          if (mode == Mode::PickFolder && index == 0) return UITheme::getFileIcon("/");
          return UITheme::getFileIcon(files[realIndex(index)]);
        },
        [this, realIndex](int index) {
          if (mode == Mode::PickFolder && index == 0) return std::string();
          return getFileExtension(files[realIndex(index)]);
        },
        // [2026-09-27] SD 浏览器: rowHeightOverride=60 升 14pt 字号, iconSizeOverride=32 放大图标。
        // [2026-11-14] 行高改用共享常量(与 loop() 的 pageItems 同口径); listCount 传给
        //   listPageStartOverride() 用于拦截"页首项 >= 当前列表长度"的过期视口。
        false, nullptr, kFileBrowserRowHeight, 32, -1, -1, listPageStartOverride(selectorIndex, listCount));
  } else {
    // 列表为空(非 PickFolder 且无文件): 提示"未找到文件"。
    const char* emptyMsg = (mode == Mode::PickFirmware) ? tr(STR_NO_BIN_FILES) : tr(STR_NO_FILES_FOUND);
    renderer.drawText(NOTOSERIF_14_FONT_ID, metrics.contentSidePadding, contentTop + 20, emptyMsg);
  }

  // Full path display (left) on the bottom line
  // [2026-12-01 功能屏蔽(用户拍板)] 底部路径行整体停画。原因: 原"左截断"算法是平方级 ——
  //   路径每超屏宽就从头部逐字符前进、每步把【剩余整条路径】重新测宽(O(n²)); 且每次 getTextWidth
  //   内部还要整串扫码点选字体(resolveTextFontId) + 中文逐字查 SD 字库 advance。
  //   真机实证: 打开长路径目录时该块单独烧 ~10s(GFX Time = 10799ms/9876ms 两帧),
  //   且该目录内每帧重绘都要重付。修复选项(每段 8 字/深度 5 层封顶/O(n) 累加测宽)已评估,
  //   用户决定先直接停画路径行 —— 10s→0, 之后想恢复再按组合方案实施。
  //   【布局不变】pathReserved 仍参与上方 contentHeight 计算、列表几何/触摸命中区域不动,
  //   仅底部留白(分隔线与路径文字一并停画, 避免留下无文字的孤立横线)。恢复时取消注释即可。
  if (false) {
    const int pathY = pageHeight - metrics.buttonHintsHeight - metrics.verticalSpacing - pathLineHeight;
    const int separatorY = pathY - metrics.verticalSpacing / 2;
    renderer.drawLine(0, separatorY, pageWidth - 1, separatorY, 3, true);

    const int pathMaxWidth = pageWidth - metrics.contentSidePadding * 2;
    // Left-truncate so the deepest directory is always visible
    const char* pathStr = basepath.c_str();
    const char* pathDisplay = pathStr;
    char leftTruncBuf[256];
    if (renderer.getTextWidth(UI_12_FONT_ID, pathStr) > pathMaxWidth) {
      const char ellipsis[] = "\xe2\x80\xa6";  // UTF-8 ellipsis (…)
      const int ellipsisWidth = renderer.getTextWidth(UI_12_FONT_ID, ellipsis);
      const int available = pathMaxWidth - ellipsisWidth;
      // Walk forward from the start until the suffix fits, skipping UTF-8 continuation bytes
      const char* p = pathStr;
      while (*p) {
        if (renderer.getTextWidth(UI_12_FONT_ID, p) <= available) break;
        ++p;
        while (*p && (static_cast<unsigned char>(*p) & 0xC0) == 0x80) ++p;
      }
      snprintf(leftTruncBuf, sizeof(leftTruncBuf), "%s%s", ellipsis, p);
      pathDisplay = leftTruncBuf;
    }
    renderer.drawText(UI_12_FONT_ID, metrics.contentSidePadding, pathY, pathDisplay);
  }

  // Help text
  // 根目录时: Books 模式按 Back=回首页(STR_HOME); 固件/文件夹选择器按 Back=取消(STR_BACK)。
  const char* backLabel =
      (basepath == "/") ? ((mode == Mode::Books) ? tr(STR_HOME) : tr(STR_BACK)) : tr(STR_BACK);
  // PickFolder 模式: Confirm 在第 0 行=选择当前文件夹、在子目录行=进入该目录, 统一用 STR_SELECT 提示。
  // PickFirmware 模式: 选中 .bin 回传路径(非"打开"), 用 STR_SELECT; 目录仍用 STR_OPEN 进入。
  const bool selectingFirmwareFile = mode == Mode::PickFirmware && !files.empty() && files[selectorIndex].back() != '/';
  const char* confirmLabel;
  if (mode == Mode::PickFolder) {
    confirmLabel = tr(STR_SELECT);
  } else if (files.empty()) {
    confirmLabel = "";
  } else {
    confirmLabel = selectingFirmwareFile ? tr(STR_SELECT) : tr(STR_OPEN);
  }
  const bool showNavHints = (mode == Mode::PickFolder) || !files.empty();
  const auto labels = mappedInput.mapLabels(backLabel, confirmLabel, showNavHints ? tr(STR_DIR_LEFT) : "",
                                            showNavHints ? tr(STR_DIR_RIGHT) : "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void FileBrowserActivity::render(RenderLock&&) {
  // [2026-09-16 修正] 文件菜单: 不再依赖 frameBuffer 残留(老 processRender 差分刷新在多轮叠加后残影,
  //   偶发列表完全看不见), 改走"主动重画 + 推屏"路径。步骤: clearScreen -> 完整重画
  //   header/列表/路径/按钮提示 -> 画菜单矩形 -> displayBuffer()(不传模式)。
  //   e39p1 上 displayBuffer() 默认 FAST_REFRESH 由 Ssd1680Driver 走 LUT_SOFT: 不闪、无余影
  //   (见 GfxRenderer.cpp:1635 注释); 仅 FULL/HALF 才走 LUT_GC 黑闪强清。Settings/ImageViewer/
  //   PhonePush 的 OptionPopup 弹框均用同一条"主动重画 + displayBuffer()"路径、无黑闪, 故本菜单
  //   无需 FULL_REFRESH。背景一定不丢(已整帧重画), 且 LUT_SOFT 本身无残影, 旧的列表消失 bug 不复现。
  if (fileMenuPopup.isActive()) {
    renderer.clearScreen();                       // 清白(0xFF), 然后下方重画覆盖
    drawFileBrowserContent();                      // 主动画列表到 frameBuffer, 不依赖残留
    fileMenuPopup.render(renderer);                // 画菜单矩形(OptionPopup::render 不调 displayBuffer)
    renderer.displayBuffer();  // 默认 FAST_REFRESH -> e39p1 LUT_SOFT, 不闪无余影(与设置弹框一致)
    return;
  }

  // [2026-09-17] 删除确认弹框: 覆盖式 OptionPopup, 保留文件列表背景。先整帧重画列表作为底层,
  //   再用 processRender 把"是否删除 <名称>?"确认框叠加在其上(内部不 clearScreen, 仅覆盖绘制 + 推屏),
  //   即 SettingsActivity 同款"保留背景"弹框行为。
  if (deleteConfirmPopup.isActive()) {
    renderer.clearScreen();
    drawFileBrowserContent();                                // 背景: 文件列表
    deleteConfirmPopup.processRender(renderer, mappedInput); // 叠加确认框 + 内部 displayBuffer()
    return;
  }

  // [2026-11-23] 字体切换确认弹框: 与删除确认框同款覆盖式绘制(背景列表 + 叠加弹框)。
  if (fontSwitchPopup.isActive()) {
    renderer.clearScreen();
    drawFileBrowserContent();                                 // 背景: 文件列表
    fontSwitchPopup.processRender(renderer, mappedInput);     // 叠加"切换为此字体?"确认框 + 推屏
    return;
  }

  // [2026-08-29 修复] 文件菜单(初次方案, 已废弃为可靠版): 走 processRender 跳过 clearScreen——
  //   保留 frameBuffer 旧内容。保留这段作为注释, 解释为何换成上面的可靠版。
  //   【保留旧逻辑在 isActive() 之外是因为】 processRender 路径仍可用(FAST 刷新、几乎不闪),
  //   但在 e-ink 屏残影状态下不可靠, 故菜单激活时改走上面的"主动重画 + FULL_REFRESH"。
  //   (下列代码实际是菜单未激活时的常规 render, 与 processRender 路径互斥。)
  if (fileMenuPopup.processRender(renderer, mappedInput)) return;  // 菜单激活但 isActive 未及时同步时的回退路径

  // [2026-08-29] 菜单未激活: clearScreen + 画内容 + FAST_REFRESH 推屏(差分刷新, 不闪, 但依赖 e-ink 状态同步)
  renderer.clearScreen();
  drawFileBrowserContent();
  renderer.displayBuffer();
}

size_t FileBrowserActivity::findEntry(const std::string& name) const {
  for (size_t i = 0; i < files.size(); i++)
    if (files[i] == name) return i;
  return 0;
}
