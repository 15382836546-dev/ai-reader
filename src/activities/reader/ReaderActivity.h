#pragma once
#include <memory>

#include "activities/Activity.h"
#include "activities/home/FileBrowserActivity.h"

class Epub;
class Xtc;
class Txt;
class Pdf;
class Mobi;  // 旧版 MOBI 解析器: 解 MOBI 重组临时 EPUB 后复用 EpubReaderActivity

// [2026-10-27 fix A] EPUB 开书失败分类: 区分"永久损坏(重启无效)"与"瞬时 OOM(重启堆全新或可成功)"。
// 与 lib/Epub/Epub.h 的 Epub::LoadError 语义对应, 在头文件中本地定义以避免把 Epub 完整类型引入此头。
enum class EpubLoadError { None, OutOfMemory, Permanent };

class ReaderActivity final : public Activity {
  std::string initialBookPath;
  std::string currentBookPath;  // Track current book path for navigation
  bool allowFastInitialRefresh;
  // Non-static (unlike the other loaders): draws the first-open indexing popup, which needs the renderer.
  // outError —— 可选, 返回本次开书失败分类(EpubLoadError); 成功时置 None。供 onEnter 决策:
  //   Permanent(文件损坏/缺失/解析失败) → 报错退回, 不重启; OutOfMemory(瞬时) → 静默重启重开。
  std::unique_ptr<Epub> loadEpub(const std::string& path, EpubLoadError* outError = nullptr);
  // 解 MOBI 并重组临时 EPUB, 返回可复用的 Epub 对象(索引弹窗逻辑与 loadEpub 一致)。
  std::unique_ptr<Epub> loadMobi(const std::string& path, EpubLoadError* outError = nullptr);
  static std::unique_ptr<Xtc> loadXtc(const std::string& path);
  static std::unique_ptr<Txt> loadTxt(const std::string& path);
  static std::unique_ptr<Pdf> loadPdf(const std::string& path);
  static bool isMobiFile(const std::string& path);
  static bool isXtcFile(const std::string& path);
  static bool isTxtFile(const std::string& path);
  static bool isPdfFile(const std::string& path);
  static bool isBmpFile(const std::string& path);
  static bool isImageFile(const std::string& path);  // png/jpg/jpeg -> 走图片查看器(ImageViewerActivity)

  void goToLibrary(const std::string& fromBookPath = "");
  void onGoToEpubReader(std::unique_ptr<Epub> epub);
  void onGoToXtcReader(std::unique_ptr<Xtc> xtc);
  void onGoToTxtReader(std::unique_ptr<Txt> txt);
  void onGoToPdfReader(std::unique_ptr<Pdf> pdf);
  void onGoToBmpViewer(const std::string& path);
  void onGoToImageViewer(const std::string& path);

  void onGoBack();
  int initialRefreshCountdown() const;

 public:
  explicit ReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string initialBookPath,
                          bool allowFastInitialRefresh)
      : Activity("Reader", renderer, mappedInput),
        initialBookPath(std::move(initialBookPath)),
        allowFastInitialRefresh(allowFastInitialRefresh) {}
  void onEnter() override;
  bool isReaderActivity() const override { return true; }
};
