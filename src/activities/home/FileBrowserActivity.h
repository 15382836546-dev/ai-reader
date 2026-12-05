#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "RecentBooksStore.h"
#include "activities/Activity.h"
#include "components/OptionPopup.h"
#include "util/ButtonNavigator.h"

class FileBrowserActivity final : public Activity {
 public:
  // Books = standard reader browser; PickFirmware = filter to .bin only and return path via ActivityResult;
  // PickFolder = 作为"移动到"的子活动, 仅列目录, 第 0 行固定为"选择当前文件夹", 选中某子目录则进入继续浏览,
  //   最终把选中的目录路径经 ActivityResult{FilePathResult} 回传给父活动(真正的移动由父活动执行 Storage.rename)。
  enum class Mode { Books, PickFirmware, PickFolder };

 private:
  // Deletion
  bool removeDirFile(const std::string& fullPath);

  // ---- 文件操作菜单(短按 Confirm 弹出) ----
  // 【作用】对选中文件弹出操作菜单: 普通文件=打开/删除; 图片文件=打开/设置为关机壁纸/删除。
  //        目录不弹菜单, 直接导航进入; PickFirmware 模式保持"选中即返回路径"的原行为。
  void openFileMenu(const std::string& fullPath, const std::string& entry);
  // 【作用】执行菜单选中项: idx 为菜单内索引(0=打开, 图片时 1=设为关机壁纸, 末项=删除)。
  void handleFileMenuSelection(int idx);
  // 【作用】执行"导入字体"菜单项: 把选中的 .cpfont 经 FontInstaller::importFromSd 拷入受管目录,
  //       成功后 markRegistryDirty()(异步重扫), 失败弹错误提示。仅对 .cpfont 文件有效。
  void importFont(const std::string& fullPath, const std::string& entry);
  // 【作用】执行真正的删除(removeDirFile)并刷新列表, **不含任何确认交互**。
  //   [2026-08-29] 长按删除入口已移除, 现仅由"文件菜单 -> Delete"调用(选中即直接删, 不再弹确认)。
  void performDelete(const std::string& fullPath);

  // ---- 重命名 / 移动到(短按 Confirm 弹出的操作菜单项) ----
  // 【作用】拉起 KeyboardEntryActivity 让用户输入新名称。
  //         文件名(含扩展名)会先经 splitBaseExt 剥掉扩展名, 键盘只预填"主名"(隐藏扩展名, 用户只改名字);
  //         目录则预填完整目录名(去掉末尾 '/')。回调里捕获 sourcePath/isFolder 并调用 handleRenameResult。
  // 【入参】fullPath —— 待重命名条目的 SD 卡绝对路径(文件或目录);
  //        entry     —— 列表显示名(目录带 '/'); 仅用于在键盘里预填当前名。
  // 【返回值】无。
  void renameEntry(const std::string& fullPath, const std::string& entry);
  // 【作用】重命名结果处理: 校验新名(非空、不含 '/')→ 拼接 parentDir/newPath →
  //         把"原扩展名"自动补回 finalName(仅文件、且原子确有扩展名时才补, 不凭空造后缀)→
  //         Storage.exists 查重 → Storage.rename(old, new) → loadFiles + 重选重命名后的条目。
  // 【入参】sourcePath —— 原绝对路径; isFolder —— 原条目是否为目录(决定新名是否补 '/', 目录不补扩展名);
  //        newName     —— 键盘返回的新"主名"(已不含扩展名)。
  // 【返回值】无。
  void handleRenameResult(const std::string& sourcePath, bool isFolder, const std::string& newName);
  // 【作用】拉起 PickFolder 模式的 FileBrowserActivity(子活动, 起始目录=源条目父目录)让用户选目标目录,
  //         回调里捕获 sourcePath/baseName 并调用 handleMoveResult。
  // 【入参】fullPath —— 待移动条目的绝对路径(文件或目录, 目录带 '/');
  //        entry     —— 列表显示名(仅用于取 baseName)。
  // 【返回值】无。
  void moveEntry(const std::string& fullPath, const std::string& entry);
  // 【作用】移动结果处理: 校验目标目录非空 → 计算 target=destDir/baseName →
  //         禁止"把目录移进自身或子目录"、查重 → Storage.rename(source, target) → loadFiles + 刷新。
  // 【入参】destDir —— PickFolder 子活动回传的目标目录绝对路径(必定以 '/' 结尾)。
  // 【返回值】无。
  void handleMoveResult(const std::string& destDir);

  ButtonNavigator buttonNavigator;

  size_t selectorIndex = 0;

  bool lockLongPressBack = false;
  // True when this activity was entered while Confirm was already held; we must swallow the next
  // release so we don't immediately auto-open the first entry.
  bool lockNextConfirmRelease = false;
  // [2026-09-20] 长按 Confirm 触发文件操作菜单后置 true; Confirm 物理松开前一直吞掉输入,
  //   防止"释放沿"又打开条目。仅在 Confirm 松开后复位(对齐 RecentBooksActivity::longPressFired)。
  bool longPressFired = false;

  // 文件操作菜单弹窗及其状态: fileMenuActive=菜单已弹出待处理;
  // menuFilePath/menuEntry=菜单对应的文件绝对路径与列表显示名(回调里要用, 故存为成员)。
  OptionPopup fileMenuPopup;
  bool fileMenuActive = false;
  std::string menuFilePath;
  std::string menuEntry;
  bool menuHasWallpaperOption = false;  // true=该文件是图片, 菜单含"设为关机壁纸"项
  bool menuIsFolder = false;            // true=本次菜单针对的是目录(首项是"进入"而非"打开")
  bool menuIsFont = false;              // true=本次菜单针对的是 .cpfont 字体文件(首项是"导入字体"而非"打开")

  // [2026-09-17] 删除确认弹框(覆盖式 OptionPopup, 保留文件列表背景): 选中菜单"删除"后先弹
  //   "是否删除 <名称>?", 确认(idx=1)才真正删, 取消(idx=0)留在列表不删。
  OptionPopup deleteConfirmPopup;
  std::string pendingDeletePath_;  // 待删文件/目录绝对路径(确认回调里交给 performDelete)

  // [2026-11-23] 字体切换确认弹框(与 deleteConfirmPopup 同款覆盖式 OptionPopup):
  //   短按 .cpfont/.font 字体文件后先弹"切换为此字体?", 确认(idx=1)才执行导入+切换,
  //   取消(idx=0)留在列表不动 —— 防止误触直接发起数 MB 拷贝并替换当前阅读字体。
  OptionPopup fontSwitchPopup;
  std::string pendingFontSwitchPath_;   // 待切换字体文件的绝对路径(确认回调里交给 importFont)
  std::string pendingFontSwitchEntry_;  // 列表显示名(回调里传给 importFont 记日志)

  // "移动到"进行中: 记下源条目的绝对路径与 baseName, 供 PickFolder 子活动回传后拼接目标路径。
  std::string pendingMoveSource;
  std::string pendingMoveBaseName;

  Mode mode = Mode::Books;

  // Files state
  std::string basepath = "/";
  std::vector<std::string> files;
  std::unique_ptr<char[]> fileNameBuffer;

  // [2026-10-24] 延迟扫描状态: 进入/切换文件夹时先填缓存或显示"加载中", 真正的 SD 枚举推迟到 loop() 内 doScan,
  //   消除实测的进入首帧 1854ms 阻塞。loading_ 期间 drawFileBrowserContent 改画"加载中"。
  bool loading_ = false;
  bool pendingScan_ = false;
  std::string postScanSelect_;  // 扫描完成后要定位选中的条目名(导航回上层/改名/移动后置位)

  // Data loading
  void loadFiles();
  size_t findEntry(const std::string& name) const;
  // [2026-10-24] 目录结构缓存 + 延迟扫描(实现见 .cpp):
  //   requestLoadFiles(): onEnter/导航调用, 不阻塞——缓存命中即填列表(瞬时), 未命中置 loading_ 待 loop() 里 doScan 真正枚举 SD。
  //   doScan(): 在 loop() 内同步枚举当前目录 + 算剩余空间, 写回缓存, 解除 loading_, 重绘。
  //   applyPostScanSelect(): 扫描完成后把 selectorIndex 定位到 postScanSelect_ 指定的条目(导航/改名/移动后用)。
  void requestLoadFiles();
  void doScan();
  void applyPostScanSelect();
  // 【作用】画 FileBrowser 主体内容(header / 文件列表 / 路径 / 按钮提示)到 frameBuffer。
  //   不调 clearScreen 也不调 displayBuffer, 由 render() 控制, 用于菜单激活时主动重画保证背景不丢。
  void drawFileBrowserContent();

 public:
  explicit FileBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string initialPath = "/",
                               Mode mode = Mode::Books)
      : Activity("FileBrowser", renderer, mappedInput),
        mode(mode),
        basepath(initialPath.empty() ? "/" : std::move(initialPath)) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
};
