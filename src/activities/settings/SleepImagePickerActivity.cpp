#include "SleepImagePickerActivity.h"

#include <Bitmap.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <JpegToBmpConverter.h>
#include <Logging.h>
#include <PngToBmpConverter.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "activities/ActivityManager.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "I18nKeys.h"

static const char* const TAG = "SleepImg";

namespace {
// 预览临时 BMP 的转换目标尺寸(仅决定解码分辨率,实际绘制时再按屏幕预览框自适应缩放)。
constexpr int kPrevW = 240;
constexpr int kPrevH = 300;
// 列表行高(逻辑屏 768 高,单行文件名 36 足够)。
constexpr int kRowH = 36;
// 递归深度与总数上限:避免病态目录撑爆任务栈或列表内存(无 PSRAM 工程)。
constexpr int kMaxDepth = 10;
constexpr size_t kMaxImages = 600;

// 【作用】按扩展名判断是否为受支持的图片文件(.bmp/.png/.jpg/.jpeg,大小写不敏感由 FsHelpers 处理)。
// 【入参】name — 文件名(含扩展名)。
// 【返回值】bool — true=图片;false=否。
bool isImageFile(const std::string& name) {
  return FsHelpers::hasBmpExtension(name) || FsHelpers::hasPngExtension(name) || FsHelpers::hasJpgExtension(name);
}

// 【作用】取路径末尾文件名(最后一个 '/' 之后)。
// 【入参】path — 完整路径。
// 【返回值】std::string — 文件名(无目录)。
std::string basename(const std::string& path) {
  const size_t p = path.find_last_of('/');
  return (p == std::string::npos) ? path : path.substr(p + 1);
}

// 【作用】把文件路径按字节拷贝到目标(无 PSRAM,512B 栈缓冲分块读写,绝不整文件读入堆)。
// 【入参】src — 源路径;dst — 目标路径。
// 【返回值】bool — true=拷贝成功且字节数一致;false=打开失败或字节数不符。
bool copyFile(const std::string& src, const std::string& dst) {
  HalFile s, d;
  if (!Storage.openFileForRead("SLP", src, s)) return false;
  if (!Storage.openFileForWrite("SLP", dst, d)) {
    s.close();
    return false;
  }
  uint8_t buf[512];
  const uint64_t total = s.fileSize64();
  uint64_t done = 0;
  while (done < total) {
    const size_t want = static_cast<size_t>(std::min<uint64_t>(sizeof(buf), total - done));
    const int got = s.read(buf, want);
    if (got <= 0) break;
    d.write(buf, static_cast<size_t>(got));
    done += static_cast<uint64_t>(got);
  }
  s.close();
  d.close();
  return total > 0 && done == total;
}

// 【作用】递归遍历目录,收集图片完整路径。隐藏目录(名以 '.' 开头,如 /.crosspoint)整体跳过,
//         避免把转换产出的临时/壁纸 BMP 也扫进列表。
// 【入参】dir — 当前目录(末尾已带 '/');depth — 递归深度;out — 输出容器。
// 【返回值】bool — true=继续;false=已达 kMaxImages 上限(提前终止)。
bool walk(const std::string& dir, int depth, std::vector<std::string>& out) {
  if (depth > kMaxDepth) return true;
  if (out.size() >= kMaxImages) return false;
  HalFile d = Storage.open(dir.c_str());
  if (!d || !d.isDirectory()) return true;
  for (HalFile f = d.openNextFile(); f; f = d.openNextFile()) {
    char nm[256];
    f.getName(nm, sizeof(nm));
    const std::string name(nm);
    if (name.empty() || name == "." || name == "..") {
      f.close();
      continue;
    }
    std::string full = dir;
    if (!full.empty() && full.back() != '/') full += '/';
    full += name;
    if (f.isDirectory()) {
      f.close();
      if (!name.empty() && name[0] == '.') continue;  // 跳过隐藏目录
      if (!walk(full, depth + 1, out)) {
        d.close();
        return false;
      }
    } else {
      if (isImageFile(name)) out.push_back(full);
      f.close();
    }
    if (out.size() >= kMaxImages) {
      d.close();
      return false;
    }
  }
  d.close();
  return true;
}

// 【作用】把 text 截到 maxW 像素内(超长加省略号)。
// 【入参】r — 渲染器;text — 原串;maxW — 最大像素宽;fontId — 字号。
// 【返回值】std::string — 截断后的串。
std::string trimToWidth(GfxRenderer& r, const std::string& text, int maxW, int fontId) {
  if (r.getTextWidth(fontId, text.c_str()) <= maxW) return text;
  std::string out = text;
  while (!out.empty() && r.getTextWidth(fontId, (out + "…").c_str()) > maxW) out.pop_back();
  return out + "…";
}
}  // namespace

// 【作用】进入界面:确保 /.crosspoint 目录存在,扫描图片,默认高亮当前息屏图或第一张,准备预览。
// 【入参】无。
// 【返回值】无。
void SleepImagePickerActivity::onEnter() {
  Activity::onEnter();
  Storage.ensureDirectoryExists("/.aireader");
  scanImages();

  // 默认选中当前息屏图片(SETTINGS.sleepImagePath),没有则选中第一张。
  selected_ = 0;
  if (!images_.empty() && SETTINGS.sleepImagePath[0] != '\0') {
    for (size_t i = 0; i < images_.size(); ++i) {
      if (images_[i] == SETTINGS.sleepImagePath) {
        selected_ = static_cast<int>(i);
        break;
      }
    }
  }
  decodePreviewForSelection();
  requestUpdate();
}

// 【作用】递归扫描 sdcard 根目录下的所有图片。
// 【入参】无。
// 【返回值】无。
void SleepImagePickerActivity::scanImages() {
  images_.clear();
  walk("/", 0, images_);
  LOG_INF(TAG, "scanned %u images", (unsigned)images_.size());
}

// 【作用】为当前选中项准备预览用 BMP:
//         - BMP 来源:直接指向原文件(Bitmap 可解析)。
//         - PNG/JPG 来源:转换到临时 BMP(kPreviewBmp)供预览。
// 【入参】无。
// 【返回值】无。
void SleepImagePickerActivity::decodePreviewForSelection() {
  previewValid_ = false;
  previewPath_.clear();
  if (images_.empty() || selected_ < 0 || selected_ >= static_cast<int>(images_.size())) return;
  const std::string& src = images_[static_cast<size_t>(selected_)];

  if (FsHelpers::hasBmpExtension(src)) {
    // BMP 直接预览原文件,无需解码。
    previewPath_ = src;
    previewValid_ = true;
    return;
  }

  // PNG/JPG -> 临时 BMP(kPreviewBmp),解码器在堆上分配(单张、选完即释放,安全)。
  HalFile srcFile, tmpFile;
  if (!Storage.openFileForRead("PREV", src, srcFile)) return;
  if (!Storage.openFileForWrite("PREV", kPreviewBmp, tmpFile)) {
    srcFile.close();
    return;
  }
  bool ok = false;
  if (FsHelpers::hasPngExtension(src)) {
    ok = PngToBmpConverter::pngFileToBmpStreamWithSize(srcFile, tmpFile, kPrevW, kPrevH);
  } else {
    ok = JpegToBmpConverter::jpegFileToBmpStreamWithSize(srcFile, tmpFile, kPrevW, kPrevH);
  }
  srcFile.close();
  tmpFile.flush();
  tmpFile.close();
  if (ok) {
    previewPath_ = kPreviewBmp;
    previewValid_ = true;
  }
}

// 【作用】把当前选中图片落盘为 /.crosspoint/sleep_wallpaper.bmp(即 SleepActivity 实际渲染的壁纸),
//         并把来源记入 SETTINGS.sleepImagePath、把息屏模式切到 CUSTOM、保存设置。
// 【入参】无。
// 【返回值】无。
void SleepImagePickerActivity::setWallpaper() {
  if (images_.empty() || selected_ < 0 || selected_ >= static_cast<int>(images_.size())) {
    done_ = true;  // 无图可设,进入失败弹窗
    return;
  }
  const std::string& src = images_[static_cast<size_t>(selected_)];
  bool ok = false;

  if (FsHelpers::hasBmpExtension(src)) {
    // BMP 直接拷贝(不做二次抖动,保真)。
    ok = copyFile(src, kWallpaperBmp);
  } else if (FsHelpers::hasPngExtension(src)) {
    HalFile s, d;
    if (Storage.openFileForRead("SLP", src, s) && Storage.openFileForWrite("SLP", kWallpaperBmp, d)) {
      ok = PngToBmpConverter::pngFileToBmpStream(s, d, /*crop=*/true);  // 全屏分辨率
      s.close();
      d.flush();
      d.close();
    }
  } else {  // jpg
    HalFile s, d;
    if (Storage.openFileForRead("SLP", src, s) && Storage.openFileForWrite("SLP", kWallpaperBmp, d)) {
      ok = JpegToBmpConverter::jpegFileToBmpStream(s, d, /*crop=*/true);
      s.close();
      d.flush();
      d.close();
    }
  }

  if (ok) {
    strncpy(SETTINGS.sleepImagePath, src.c_str(), sizeof(SETTINGS.sleepImagePath) - 1);
    SETTINGS.sleepImagePath[sizeof(SETTINGS.sleepImagePath) - 1] = '\0';
    SETTINGS.sleepScreen = CrossPointSettings::SLEEP_SCREEN_MODE::CUSTOM;
    SETTINGS.saveToFile();
    LOG_INF(TAG, "sleep wallpaper set -> %s", src.c_str());
  } else {
    LOG_ERR(TAG, "failed to set sleep wallpaper from %s", src.c_str());
  }
  done_ = true;
  requestUpdate();
}

// 【作用】每帧轮询:处理成功弹窗、Back 退出、Confirm 设置、列表上下/翻页导航。
// 【入参】无。
// 【返回值】无。
void SleepImagePickerActivity::loop() {
  // 1) 已设置完成:展示结果弹窗,Back/Confirm 均返回 Settings。
  if (done_) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Back) ||
        mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      finish();
    }
    return;
  }

  // 2) Back 退出(壁纸不变)。
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    finish();
    return;
  }

  // 3) Confirm 设置当前选中为息屏壁纸。
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    setWallpaper();
    return;
  }

  // 4) 列表导航:Up/Down 移动一项,Left/Right 翻一页(可见行数)。
  const int n = static_cast<int>(images_.size());
  if (n > 0) {
    auto moveTo = [&](int idx) {
      idx = std::max(0, std::min(n - 1, idx));
      if (idx != selected_) {
        selected_ = idx;
        decodePreviewForSelection();
        requestUpdate();
      }
    };
    if (mappedInput.wasPressed(MappedInputManager::Button::Up)) {
      moveTo(selected_ - 1);
      return;
    }
    if (mappedInput.wasPressed(MappedInputManager::Button::Down)) {
      moveTo(selected_ + 1);
      return;
    }
    if (mappedInput.wasPressed(MappedInputManager::Button::Left)) {
      moveTo(selected_ - 5);
      return;
    }
    if (mappedInput.wasPressed(MappedInputManager::Button::Right)) {
      moveTo(selected_ + 5);
      return;
    }
  }
}

// 【作用】在 RenderLock 保护下绘制整页:标题栏 + 左侧文件列表(高亮选中) + 右侧预览框。
//         若 done_,再叠加结果对话框(成功/失败)。
// 【入参】RenderLock&& —— 渲染互斥锁,函数返回时自动释放。
// 【返回值】无。
void SleepImagePickerActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();    // 552
  const int pageHeight = renderer.getScreenHeight();  // 768
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentBottom = pageHeight - metrics.buttonHintsHeight;

  // 标题栏:右侧显示图片总数。
  char hdrRight[16];
  snprintf(hdrRight, sizeof(hdrRight), "%u", (unsigned)images_.size());
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_SET_SLEEP_IMAGE),
                 hdrRight);

  // 左右分栏。
  const int listX = metrics.contentSidePadding;
  const int listW = 230;
  const int previewX = listX + listW + 12;
  const int previewBoxW = pageWidth - previewX - 12;

  const int n = static_cast<int>(images_.size());
  const int pageItems = std::max(1, (contentBottom - contentTop) / kRowH);
  if (n > pageItems) {
    if (scrollOffset_ > n - pageItems) scrollOffset_ = n - pageItems;
    if (scrollOffset_ < 0) scrollOffset_ = 0;
  } else {
    scrollOffset_ = 0;
  }

  if (n == 0) {
    renderer.drawCenteredText(UI_12_FONT_ID, contentTop + (contentBottom - contentTop) / 2, tr(STR_NO_IMAGES_FOUND));
  } else {
    const int visible = std::min(n, scrollOffset_ + pageItems);
    for (int i = scrollOffset_; i < visible; ++i) {
      const int ry = contentTop + (i - scrollOffset_) * kRowH;
      Rect row{listX, ry, listW, kRowH - 4};
      const bool sel = (i == selected_);
      if (sel) {
        // 选中行:黑色填充高亮 + 白字。
        renderer.drawRoundedRect(row.x, row.y, row.width, row.height, 1, 4, true);
      }
      const int tx = row.x + 6;
      const int tw = row.width - 12;
      const std::string label = trimToWidth(renderer, basename(images_[static_cast<size_t>(i)]), tw, UI_12_FONT_ID);
      renderer.drawText(UI_12_FONT_ID, tx, row.y + (row.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2,
                        label.c_str(), /*black=*/!sel);
    }
    if (n > pageItems) {
      char more[32];
      snprintf(more, sizeof(more), "+%d more", n - pageItems);
      renderer.drawCenteredText(UI_12_FONT_ID, contentBottom - 4, more);
    }
  }

  // 右侧预览框。
  const int previewBoxH = contentBottom - contentTop - 24;  // 下方留 24px 给文件名
  renderer.drawRoundedRect(previewX, contentTop, previewBoxW, previewBoxH, 1, 6, false);
  if (previewValid_ && !previewPath_.empty()) {
    HalFile pf;
    if (Storage.openFileForRead("PREV", previewPath_.c_str(), pf)) {
      Bitmap bmp(pf, true);
      if (bmp.parseHeaders() == BmpReaderError::Ok) {
        // 等比适配进预览框并居中。
        const float scale = std::min(static_cast<float>(previewBoxW) / bmp.getWidth(),
                                     static_cast<float>(previewBoxH) / bmp.getHeight());
        const int dw = static_cast<int>(bmp.getWidth() * scale);
        const int dh = static_cast<int>(bmp.getHeight() * scale);
        const int dx = previewX + (previewBoxW - dw) / 2;
        const int dy = contentTop + (previewBoxH - dh) / 2;
        renderer.drawBitmap(bmp, dx, dy, dw, dh, 0, 0);
      }
      pf.close();
    }
  } else if (n > 0) {
    renderer.drawCenteredText(UI_12_FONT_ID, contentTop + previewBoxH / 2, tr(STR_NO_PREVIEW));
  }
  // 预览框下方当前选中文件名。
  if (n > 0 && selected_ < n) {
    const std::string label =
        trimToWidth(renderer, basename(images_[static_cast<size_t>(selected_)]), previewBoxW - 8, UI_12_FONT_ID);
    renderer.drawText(UI_12_FONT_ID, previewX + 4, contentTop + previewBoxH + 6, label.c_str());
  }

  // 底部按钮提示。
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", tr(STR_SET_SLEEP_IMAGE), "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  // 结果弹窗(设置完成后)。
  if (done_) {
    constexpr int bw = 380, bh = 160, br = 10;
    const int bx = (pageWidth - bw) / 2;
    const int by = (pageHeight - bh) / 2;
    renderer.drawRoundedRect(bx, by, bw, bh, 1, br, true);
    renderer.drawRoundedRect(bx, by, bw, bh, 1, br, false);
    const char* msg = SETTINGS.sleepImagePath[0] != '\0' ? tr(STR_SLEEP_IMG_SET) : tr(STR_SLEEP_IMG_FAIL);
    UITheme::drawCenteredWrappedText(renderer, Rect{bx + 16, by + 16, bw - 32, bh - 56}, UI_12_FONT_ID, msg, 3, true,
                                     EpdFontFamily::REGULAR, UITheme::TextVerticalAlignment::CENTER);
    renderer.drawText(UI_12_FONT_ID, bx + 16, by + bh - 24, tr(STR_BACK_DONE));
  }

  renderer.displayBuffer();
}
