#include "PhonePushActivity.h"

#include <GfxRenderer.h>
#include <HalDisplay.h>  // 全局 display 对象: releasePrevFrameBuffer()/ensurePrevFrameBuffer()/forceFullClearNext()/forceSoftClearNext()
#include <HalStorage.h>  // Storage.exists()：打开前校验 local_path 指向的文件是否真的存在
#include <I18n.h>
#include <WiFi.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <memory>

#include "I18nKeys.h"
#include "Logging.h"
#include "MappedInputManager.h"
#include "PhonePushBanner.h"  // PhonePushBanner[764×288, 纯行优先不旋转]：顶部云同步示意图(用户 2026-08-24 要求换图)
#include "SdCardFontSystem.h"  // [2026-11-11] 全局 sdFontSystem：界面书名/提示含中文, 需 SD 字库 CJK fallback
#include "SilentRestart.h"  // silentRestart()：_prevFb 恢复失败(低内存/碎片)时的软重启回退, 与 CloudBookDownloadActivity::onExit 一致
#include "activities/ActivityManager.h"
#include "activities/phonepush/CloudBookDownloadActivity.h"
#include "components/UITheme.h"
#include "components/icons/png64_icon.h"  // for Png64IconBitmap (其它类型 -> images/png64.png)
#include "components/icons/txt64_icon.h"  // for Txt64IconBitmap (FILE_TYPE_BOOK 0 -> images/txt64.png)
#include "esp_heap_caps.h"                // heap_caps_get_free_size / heap_caps_get_largest_free_block
#include "fontIds.h"
#include "freertos/FreeRTOS.h"       // for uxTaskGetStackHighWaterMark2
#include "freertos/task.h"           // for uxTaskGetStackHighWaterMark2(nullptr)
#include "network/HttpApi.h"         // Http::DELETECLOUDITEM：删除云端记录接口(配合 device_id + ids)
#include "network/HttpDownloader.h"  // HttpDownloader::closeCachedConnections()：getCloudList 完成后回收缓存的 TLS 连接
#include "network/ReaderApi.h"
#include "network/TaskWorker.h"     // TaskWorker::instance().submit()：常驻后台线程, 承接所有 pthread 网络任务
#include "network/WifiReconnect.h"  // connectSavedWifiBlocking()：worker 用的阻塞连网(扫描先行 + setAutoReconnect(false))
#include "util/DeviceUtils.h"
#include "util/UrlUtils.h"  // UrlUtils::encodeQueryParam：对 query 参数值做百分号编码, 转义空格/'/"/&/= 等

const char* const TAG = "PhonePush";

namespace {
// 顶部"云同步示意图"区域高度。
//   由 [横幅图像高度 + 状态文本 + 分隔] 三段组成 —— 用户 2026-08-24 要求参照截图把原本
//   "Completed Download Tasks" 单行文字区换成 phonepush.png 横幅图 + 英文状态文本。
//   横幅图像使用 drawImageScaled 把 PhonePushBanner(764×288) 最近邻缩放到屏幕目标矩形。
//   平衡"插图显眼的视觉权重"与"列表仍能露出至少一项内容"，故图像高度取 200 而非自然 288。
constexpr int kBannerImgHeight = 200;
// 横幅图与列表之间的英文状态行 + 可选分页指示器所占的高度。
constexpr int kBannerStatusHeight = 56;
// 顶部"云同步示意图"区总高度(= banner 图 + 状态行)。为避免与下方列表区域重叠,
//   render() 把 contentTop 推到 bannerTop + kTopBannerHeight + metrics.verticalSpacing。
constexpr int kTopBannerHeight = kBannerImgHeight + kBannerStatusHeight;
// 列表区上方居中显示的标题: 通过 STR_PHONE_PUSH_CLOUD 走 i18n, zh/jp 用户也能看到对应语言的标题
//   (避免"英文铁律"误解, 实际上 i18n 完整即可本地化, 见 settings::LanguageSelectActivity)。
// 底部 App 绑定提示条高度。
constexpr int kBottomHintHeight = 32;
// 分页指示器文字与列表/提示条之间的间距。
constexpr int kPaginationMargin = 6;
// 列表中每页最大文件数（由内容高度动态计算，这里只给一个最小兜底）。
constexpr int kMinPageItems = 1;
// 云端列表单项行高（本界面专用，独立于 Lyra 主题默认 60px）。
//   取 66：768×552 竖屏下内容区高 contentHeight≈337，337/66≈5 项/页（与原 60px 同为 5 项），
//   既保持每页项数不变，又比默认 60px 略高，使"选中线框"更明显地包裹单个 item。
//   注：mappedInput 触摸命中仍走主题 getListRowStep(true)=60；因 110 与 60 相差较大，
//       首屏 5 项内触摸索引映射一致，不会错位。
//   【2026-09-17 改为"纯兜底返回值"】本值不再是步距下限, 也不再参与 std::max 钳制。
//   当前每项只画【图标 + 文件名(单行)】, 真正步距由 cloudListRowStride() 按文件名实际渲染行高算出:
//   contentH = max(kCloudIconSize, 文件名行高) + kCloudListTopPad + kCloudListBottomPad + kCloudItemGap。
//   仅当字体指标取不到(maxTitleH<=0, 极端兜底)时, cloudListRowStride() 才直接返回本值 110。
//   原"三行文字"布局(文件名+类型名+路径)已于 2026-09-17 移除, 故不再有"三行行高溢出线框"问题。
constexpr int kCloudRowHeight = 110;

// ── 云端列表项"线框内图标+文件名"的排版参数 ───────────────────────────────────
//   这些值共同决定每项真实高度 → 决定线框高度 → 决定行步距。三处调用方
//   (loop() 触摸/翻页、drawPageContent 分页指示、drawCloudList 绘制) 必须用同一套值 +
//   同一个 cloudListRowStride(), 否则分页指示/触摸命中会与绘制错位。
constexpr int kCloudItemGap = 8;         // 相邻两个 item 线框之间的可见间隙(原局部 kItemGap)
constexpr int kCloudListTopPad = 24;     // 线框内【顶部】内边距: 图标/文件名组从这里起的垂直居中基准
constexpr int kCloudListBottomPad = 16;  // 线框内【底部】内边距: 保证图标/文件名组不贴框底
// [2026-09-17] 云端列表项图标边长(px)。两处调用方共用: cloudListRowStride() 定线框高、drawCloudList() 绘制。
//   必须与预格式化位图的真实边长一致: txt64/png64 均为 36×36 1bpp(180B)。若写成 42, drawIcon 会按
//   rowBytes=6 读到 252B, 越界 72B 读穿 .rodata/DROM —— 既在列表里画出乱码, 又可能跨 flash 页触发
//   HardFault→reboot, 连带 Wi-Fi 消失。
constexpr int kCloudIconSize = 36;
// 类型判断已改由 item.type + FILE_TYPE_* 宏完成（见 iconForItem），不再依赖文件名扩展名。

// 【作用】Wi-Fi 延迟关闭宽限期(毫秒)：退出 PhonePushActivity(或 worker 拉完列表)后，不立刻关射频，
//   而是在这段时间内若再次进入本界面/触发连网(connectSavedWifiBlocking 会调 wifiRequestActive 取消),
//   则撤销关闭, 避免"退出→秒级再进入"时 Wi-Fi 刚关又被开的电量/时间浪费。默认 30 秒, 可按需调大调小。
constexpr unsigned long kWifiDeferMs = 10000;

// 【作用】在指定可用区域内绘制【左对齐 + 垂直居中】的自动换行文本（最多 maxLines 行，超长用省略号截断）。
//         复刻 UITheme::drawCenteredWrappedText 的【垂直居中】逻辑，但去掉其强制水平居中，改为贴左边界。
//         坐标语义（与 LyraTheme/drawCenteredWrappedText 一致）：renderer.drawText(fontId, x, y, ...) 的
//         x 为文本【左边缘】、y 为【行顶】，多行按 y += lineHeight 累加。
// 【入参】renderer — 当前渲染器；x — 文本左边界；y — 行区域顶部；w — 可用宽度；h — 行高(=rowHeight)；
//         fontId — 字号；text — 内容；maxLines — 最大行数；black — 是否黑色墨；style — 字体风格。
// 【返回值】无。
static void drawLeftWrappedText(const GfxRenderer& renderer, int x, int y, int w, int h, int fontId, const char* text,
                                int maxLines, bool black, EpdFontFamily::Style style) {
  if (!text || *text == '\0' || w <= 0 || h <= 0 || maxLines <= 0) return;
  // [2026-09-15] 对含 CJK 的串, renderer.drawText 会改走 fallback 字体(14pt), 但 getLineHeight(fontId)
  //   仍返回原字号行高。若用原字号布局, 14pt 汉字会溢出分配的行框。故以 resolveTextFontId 后的
  //   实际字体取行高, 让垂直居中/断行与真正渲染的字形一致。
  const int resolvedFontId = renderer.resolveTextFontId(fontId, text, style);
  const int lineHeight = renderer.getLineHeight(resolvedFontId);
  if (lineHeight <= 0) return;
  const int lineLimit = std::min(maxLines, h / lineHeight);
  if (lineLimit <= 0) return;

  // 垂直居中：文本块顶部 = 行区域顶部 + (行高 - 文本总高) / 2。
  const auto vTop = [&](int textHeight) { return y + (h - textHeight) / 2; };

  // 单行即可放下：直接绘制（左对齐）。getTextWidth 内部也会 resolve, 宽度与 drawText 一致。
  if (renderer.getTextWidth(fontId, text, style) <= w) {
    renderer.drawText(fontId, x, vTop(lineHeight), text, black, style);
    return;
  }

  // 多行：由渲染器按宽度断行（超 maxLines 自动用省略号截断），逐行左对齐绘制、垂直居中整块。
  const auto lines = renderer.wrappedText(fontId, text, w, lineLimit, style);
  int ty = vTop(static_cast<int>(lines.size()) * lineHeight);
  for (const auto& line : lines) {
    renderer.drawText(fontId, x, ty, line.c_str(), black, style);
    ty += lineHeight;
  }
}

// 【作用】根据 item.type 返回对应的【英文】类型名，用作云端列表项名称正下方的种类副标题。
//         映射与业务约定一致：0=书籍(Book) / 1=壁纸(Wallpaper) / 2=cover / 3=屏保(Screensaver) / 4=图片(Image)；
//         其余未知值返回 "Unknown"（不会触发越界，纯静态字符串）。
//         复用 ReaderApi.h 的 FILE_TYPE_* 宏，单一事实来源，避免与 iconForItem 的类型判断分叉。
// 【入参】item — 云端文件项（只读其 type 字段）。【返回值】const char* — 对应英文类型名（静态字符串，无需释放）。
// [2026-09-17 需求] 云端列表项已移除"类型名"行(只保留 图标 + 文件名), 本函数当前无调用方;
//   保留并标记 [[maybe_unused]], 便于后续需要时直接恢复类型展示, 同时避免 -Wunused-function 告警。
[[maybe_unused]] static const char* typeNameForItem(const CloudFileItem& item) {
  switch (item.type) {
    case FILE_TYPE_BOOK:
      return tr(STR_FILE_TYPE_BOOK);
    case FILE_TYPE_WALPAGE:
      return tr(STR_FILE_TYPE_WALLPAPER);
    case FILE_TYPE_BOOKCOVER:
      return tr(STR_FILE_TYPE_COVER);
    case FILE_TYPE_SCREENCOVER:
      return tr(STR_FILE_TYPE_SCREENSAVER);
    case FILE_TYPE_IMAGE:
      return tr(STR_FILE_TYPE_IMAGE);
    default:
      return tr(STR_FILE_TYPE_UNKNOWN);
  }
}

// 【作用】画一个 1px 的【灰线】矩形框（用于"未选中"的 item 圈选）。
//         墨水屏只有黑/白两态，灰阶靠抖动(dither)模拟：这里用棋盘图案 (x+y)%2==0 才落墨，
//         即每隔一个像素点一个黑点，视觉上约 50% 灰，与选中项的实线黑框形成明显区分。
//         等价于 GfxRenderer 内部 drawPixelDither<Color::DarkGray> 的图案，但那是私有模板，
//         故此处直接用公开的 drawPixel 逐点绘制（每帧仅 2*(w+h) 次调用，开销可忽略）。
// 【入参】renderer — 渲染器（drawPixel 是 const 方法，可用 const 引用）；
//         x/y — 框左上角逻辑坐标；w/h — 框宽高（<=1 直接返回，避免退化）。
// 【返回值】无。
static void drawGrayFrame(const GfxRenderer& renderer, int x, int y, int w, int h) {
  if (w <= 1 || h <= 1) return;
  const int bottom = y + h - 1;  // 下边线所在行
  const int right = x + w - 1;   // 右边线所在列
  // 上、下两条横边：x 逐列推进，(x+y) 为偶数处落墨。
  for (int px = x; px <= right; ++px) {
    if (((px + y) & 1) == 0) renderer.drawPixel(px, y, true);
    if (((px + bottom) & 1) == 0) renderer.drawPixel(px, bottom, true);
  }
  // 左、右两条竖边：y 逐行推进，同一棋盘判据，保证四角衔接自然。
  for (int py = y; py <= bottom; ++py) {
    if (((x + py) & 1) == 0) renderer.drawPixel(x, py, true);
    if (((right + py) & 1) == 0) renderer.drawPixel(right, py, true);
  }
}

// 【作用】把一幅 1-bit MSB-first、【纯行优先、不旋转】的位图最近邻缩放到屏幕上的 dstW × dstH 矩形区域。
//         位图按"屏幕自然朝向"编码（row 0 = 图顶、col 0 = 图左；本文件 PhonePushBanner.h 即此编码），
//         因此直接用"纯映射"落到逻辑屏幕，与 drawText 用同一套逻辑坐标约定（src col -> 屏右、src row -> 屏下），
//         方向由 GfxRenderer::drawPixel 的 orientation 变换统一处理，屏上自然正立。
//         —— 注意：此映射【不是】方阵图标的 (srcW-1-row, col) 转置；那个转置仅对 srcW==srcH 的
//            90° CCW 预编码方阵成立（见 BootActivity::drawLogoScaled）。本横幅是非方阵(764×288)、
//            且不预旋转，故必须用纯映射，否则 row>srcW 时算出负坐标 -> GFX Outside range 越界。
// 【入参】renderer — 渲染器（drawPixel 走 orientation 变换, 需非 const 引用修改 frameBuffer）；
//         bitmap — 数据, 布局 srcH 行 × srcRowBytes=(srcW+7)/8 字节/行, MSB-first, bit==0=黑墨;
//         x/y — 屏幕目标矩形左上角坐标；srcW/srcH — 位图宽高（即 .h 文件的字节维度, 本图 764×288）；
//         dstW/dstH — 屏上目标宽高（可与原图不等, 最近邻独立缩放）。
// 【返回值】无。
// 【副作用】仅修改 frameBuffer；不调 displayBuffer，由调用方负责推屏。
static void drawImageScaled(GfxRenderer& renderer, const uint8_t* bitmap, int x, int y, int srcW, int srcH, int dstW,
                            int dstH) {
  if (bitmap == nullptr || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) return;
  const int srcRowBytes = (srcW + 7) / 8;
  for (int row = 0; row < srcH; ++row) {
    for (int col = 0; col < srcW; ++col) {
      const uint8_t byte = bitmap[row * srcRowBytes + (col >> 3)];
      const bool ink = ((byte >> (7 - (col & 7))) & 1) == 0;  // bit==0 = 黑墨
      if (!ink) continue;
      // 纯映射: 源(col,row) -> 屏(x + col*dstW/srcW, y + row*dstH/srcH), 行列同向、无翻转。
      const int dx = x + col * dstW / srcW;
      const int dy = y + row * dstH / srcH;
      renderer.drawPixel(dx, dy, true);
    }
  }
}

// 【作用】在指定可用区域内居中绘制一个圆角边框对话框，框内水平+垂直居中显示一行文本（如 "Loading..."）。
//         仅用于 PhonePushActivity 的"详情拉取中"提示框，不与其它共享 drawPopup 的弹窗混用。
// 【入参】renderer — 渲染器（非 const，绘制会改 frameBuffer）；areaTop — 对话框垂直居中的区域顶部；
//         areaHeight — 可用区域高度；text — 框内文本（英文）。
// 【返回值】无。
static void drawCenteredDialog(GfxRenderer& renderer, int areaTop, int areaHeight, const char* text) {
  constexpr int kBoxW = 240, kBoxH = 72, kRadius = 8;  // 对话框尺寸（逻辑屏 552 宽，居中不超界）。
  const int bx = (renderer.getScreenWidth() - kBoxW) / 2;
  const int by = areaTop + (areaHeight - kBoxH) / 2;
  // 作用: drawRoundedRect(x, y, w, h, border, radius, fill) -> 画圆角矩形；fill=false 仅描边(空心框)。
  renderer.drawRoundedRect(bx, by, kBoxW, kBoxH, 1, kRadius, false);
  // 作用: drawCenteredText(fontId, centerY, text) -> 整屏水平居中、指定垂直中心绘制文本。
  renderer.drawCenteredText(UI_12_FONT_ID, by + kBoxH / 2, text);
}

// ===== 以下三个 helper 复制自 ReadProgressReporter, 用于从下载任务同目录的 bookId_<id> 标记文件取回
//   云端记录 id(参考 ReaderApi::setBookProgress 获取 bookId 的做法)。PhonePush 的"删除记录"操作需要这个 id
//   作为 Http::DELETECLOUDITEM 的 ids 参数。为保持改动局部在 PhonePushActivity 内, 这里就近复制一份,
//   不依赖 ReadProgressReporter 的匿名命名空间(其静态函数不可跨文件访问)。标记文件由
//   CloudBookDownloadActivity::createBookIdMarker 在书籍落盘目录内创建(空文件, 文件名 bookId_<item.id>)。
// 【作用】取文件全路径的父目录(供枚举 bookId_ 标记)。例: /Cloud/Book/x/x.txt -> /Cloud/Book/x。
static std::string bookDirOfLocal(const std::string& path) {
  const size_t lastSlash = path.find_last_of('/');
  if (lastSlash == std::string::npos) return "";  // 无斜杠 -> 无父目录
  return path.substr(0, lastSlash);               // 去掉文件名, 剩父目录
}

// 【作用】"删除记录和文件"时判定到底删【单个文件】还是【整个上级目录】(用户 2026-09-15 需求)。
//   判定规则: 取文件名的"去后缀"部分, 与它的【上一级文件夹名】比较 ——
//     • 相同 → 说明这本书是"一本书一个目录"的落盘布局(如 /Cloud/Book/XXX/XXX.txt、
//              /Cloud/Book/XXX/XXX.epub), 该目录是这本书专属的 → 连同整个目录一起删, 不留空壳目录;
//     • 不同 → 目录里还混着别的文件(如 /Cloud/Book/A/B.txt 里的 A 装了好几本书) → 只删当前文件。
//   注: 后缀只去掉【最后一个】'.' 之后的部分; 无 '.'、或以 '.' 开头(隐藏文件)时视作没有后缀。
// 【入参】filePath — 本地文件全路径(local_path), 形如 /Cloud/Book/XXX/XXX.txt。
// 【返回值】std::string — 要删除的路径: 命中规则返回【上级目录】的路径(交给 Storage.removeDir 递归删);
//              否则原样返回 filePath(交给 Storage.remove 删单文件); 路径无法解析时也原样返回。
static std::string deleteTargetPathFor(const std::string& filePath) {
  // 作用: find_last_of('/') -> size_t —— 最后一个 '/' 的位置, 用它把全路径切成"父目录 + 文件名"。
  const size_t lastSlash = filePath.find_last_of('/');
  if (lastSlash == std::string::npos || lastSlash == 0) {
    return filePath;  // 无父目录(相对文件名 / 根目录下直挂文件) → 只能删文件本身
  }
  const std::string fileName = filePath.substr(lastSlash + 1);  // 例: "XXX.txt"
  const std::string parentDir = filePath.substr(0, lastSlash);   // 例: "/Cloud/Book/XXX"

  // 取上级目录的【最后一段名字】: "/Cloud/Book/XXX" -> "XXX"(再往上的 "Book"/"Cloud" 不参与比较)
  const size_t parentSlash = parentDir.find_last_of('/');
  const std::string parentName =
      (parentSlash == std::string::npos) ? parentDir : parentDir.substr(parentSlash + 1);

  // 作用: find_last_of('.') -> size_t —— 文件名里最后一个 '.' 的位置, 用来切掉扩展名。
  const size_t dot = fileName.find_last_of('.');
  const std::string stem = (dot == std::string::npos || dot == 0) ? fileName : fileName.substr(0, dot);

  if (!stem.empty() && !parentName.empty() && stem == parentName) {
    return parentDir;  // 上级目录名 == 文件名(去后缀) → 连整个上级目录一起删
  }
  return filePath;     // 否则只删当前文件
}

// 【作用】纯数字判定(空串=false)。决定 id 段是否可作为云端记录 id。
static bool isAllDigitsLocal(const std::string& s) {
  if (s.empty()) return false;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}

// 【作用】在 dir 内查找 bookId_<id> 标记文件(由 CloudBookDownloadActivity::createBookIdMarker 写入同目录),
//         返回其中的纯数字 id; 找不到 / 非数字脏名则返回空串。
// 【入参】dir — 下载文件所在目录全路径(不以斜杠结尾亦可)。【返回值】std::string — id 串, 否则空串。
static std::string findBookIdMarkerLocal(const std::string& dir) {
  if (dir.empty()) return "";
  // 作用: Storage.open(dir, O_RDONLY) —— 只读打开目录对象; 失败 / 非目录直接返回空。
  HalFile d = Storage.open(dir.c_str(), O_RDONLY);
  if (!d || !d.isDirectory()) {
    d.close();
    return "";
  }
  constexpr int kMaxEntries = 256;  // 单目录护栏, 防坏卡枚举不前进而死循环
  char name[128];
  std::string found;
  int count = 0;
  // 作用: d.openNextFile() —— 逐个取目录下条目; 返回假对象表示枚举结束(循环终止)。
  for (HalFile f = d.openNextFile(); f && found.empty() && count < kMaxEntries; f = d.openNextFile()) {
    f.getName(name, sizeof(name));  // 取条目文件名(不含路径)
    const std::string nm(name);
    // 命中 bookId_ 前缀(7 字节)且其后为纯数字 -> 认为这是书籍 id 标记文件。
    if (nm.size() > 7 && nm.compare(0, 7, "bookId_") == 0) {
      const std::string idPart = nm.substr(7);
      if (isAllDigitsLocal(idPart)) found = idPart;
    }
    f.close();  // 关闭当前条目句柄再取下一条(避免句柄泄漏)
    ++count;
  }
  d.close();
  return found;
}
}  // namespace

// ===========================================================================
// 生命周期
// ===========================================================================

// 【作用】Activity 进入栈顶时调用：初始化状态并触发首次加载。
// 【入参】无。
// 【返回值】无。
void PhonePushActivity::onEnter() {
  Activity::onEnter();

  // [2026-11-11 用户指令] 本界面书名/提示含中文, 必须有 SD 字库(CJK fallback)才能正常渲染:
  //   静默启动路径(reopen 19)由 ensureSdReadyForReopen() begin 过 → fontsDiscovered() 为
  //   true 此处零开销; 若未来进入路径变动(如只挂 SD 没 begin 字库), 此处兜底补上。
  if (!sdFontSystem.fontsDiscovered()) {
    LOG_INF("PHX", "fonts not discovered yet, catch-up begin() in onEnter");
    sdFontSystem.begin(renderer);  // 内部 Storage.ready() 闸门: SD 未挂时安静跳过, 挂载后由再入者补
    requestUpdate();               // 首帧可能已排, 字体注册后重绘一次保证 CJK 用上 SD 字体
  }

  selectedIndex = 0;
  cloudItems.clear();
  errorMessage.clear();
  canRetry_ = false;   // [2026-10-09] 新一轮加载先清掉上一轮的可重试标志, 避免残留的"重试"提示/响应
  state = State::LOADING;
  loadAdopted_ = false;
  loadCtx_.reset();
  loadPending_ = false;  // 重置"已派发加载"闸门(进入新实例允许重新派发)

  // 【2026-08-13 重构·最终版 + 线程安全修复】Wi-Fi 凭据的 SD 读取(loadFromFile)在主线程完成:
  //   onEnter→startCloudListLoad 内 loadFromFile + 解析出 ssid/password 拷入 ctx(见 startCloudListLoad 注释)。
  //   真正的"连接/拉取/关射频"在 loadCloudListTrampoline worker 内完成, worker 只读 ctx 里的凭据、不碰 SD 卡,
  //   从而避免后台线程并发访问 FATFS → LoadStoreAlignment 崩溃(本设备 SD 卡偶发 0x107 超时)。
  //   worker 内流程：识别(已由主线程做好) → 无凭据置 noWifi(UI 提示"请先连接 Wi-Fi")；
  //   有凭据则阻塞连上 → 拉云端数据 → 全流程结束 WiFi.mode(WIFI_OFF)。
  requestUpdateAndWait();  // 先画一帧"获取列表中", worker 在后台跑连网+拉取
  // [2026-09-15 NO_MEM 修复] _prevFb(~52KB) 的释放在 startCloudListLoad() 派发 Wi-Fi worker 之前完成(见该函数注释),
  //   不再由 loop() 延迟 1500ms 释放(那会让 esp_wifi_init 在释放前就因内存不足失败)。enterMs_ 仅作历史计时保留。
  enterMs_ = millis();
  startCloudListLoad();
}

// 【作用】Activity 离开栈顶时调用：彻底清状态并回收本 Activity 持有的 DRAM。
//         replaceActivity 路径下本函数在对象析构前执行；把 vectors/strings 的 capacity 也释放掉,
//         避免 cloudItems / pendingItems_ / errorMessage 的预留空间在 Activity 销毁后仍占堆。
// 【入参】无。
// 【返回值】无。
void PhonePushActivity::onExit() {
  Activity::onExit();

  // [2026-11-11 用户指令移除] 原"非 handoff 退出一律静默重启回 Home"拦截块已删除:
  //   退出直接走 loop 的 activityManager.goHome(HomeMenuItem::PHONE_PUSH) → HomeActivity(NONE)
  //   onEnter 恢复 NVS "homesel"(进入云端前 Home 已选中 Cloud 格) → Home 光标停在"云端"图标上
  //   (用户要求), 无重启无黑闪。入口已同步改为"跳板页+静默重启直进"(reopenType=19), 会话堆占用
  //   由进入路径的全新堆兜住, 不再需要"退出重启整理"。
  //   handoff(交列表给 CloudBookDownloadActivity)场景保持下方"跳过 _prevFb 恢复"逻辑不变:
  //   [2026-09-14 交接下载页] 已把待下载项交给 CloudBookDownloadActivity: onExit 不再恢复 _prevFb。
  //   ① 下载页进入后同样要释放 _prevFb(腾 52KB 给 TLS 握手), 此处恢复出来立刻又被下载页释放, 无意义;
  //   ② 此刻刚跑完 getCloudList 握手, DRAM 最碎(实测 largest≈30KB), ensure 52KB 基本必失败 ——
  //      旧逻辑一见失败就 silentRestart(), 表现即"刚要开始下载就整机重启"(见 2026-09-14 崩溃日志);
  //   ③ 残影由下载页自身首帧 ensurePrevFrameBuffer()+forceSoftClearNext() 兜住(白刷全清), 不依赖 _prevFb 内容,
  //      故跳过恢复不影响显示。[2026-10-14 更正] ActivityManager 切换已不再清黑屏/强制 GC, 此处不可再依赖它。
  if (handoffToDownload_) {
    LOG_INF(TAG, "handoff to download: skip _prevFb restore (download page reuses released state + soft full refresh)");
    prevFbReleased_ = false;
    prevFbReallocated_ = false;
  }

  const size_t freeBefore = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  const size_t largestBefore = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);

  // 注: Wi-Fi 生命周期现由 worker 全权管理(连上→拉取→延迟关闭)。此处改为【延迟关闭】而非立即关:
  //   退出后若在 kWifiDeferMs 宽限期内再次进入本界面(重新连网会调 wifiRequestActive 取消), 则不会立刻又关又开;
  //   宽限期到点且无新激活请求, 由主循环的 wifiKeepAliveTick() 真正关射频。
  wifiScheduleDeferredOff(kWifiDeferMs);  // 延迟关射频省电(可撤销)
  // 作用: 通知 worker 本 Activity 已退出；worker 完成后会丢弃结果，不搬迁到已无用的界面。
  //       不 join：detached 线程无法 join；ctx 仍被 worker 的 shared_ptr 持有，worker 结束前不会被释放，无悬空。
  if (loadCtx_) {
    std::lock_guard<std::mutex> lk(loadCtx_->mtx);
    loadCtx_->cancelled = true;
  }
  loadCtx_.reset();  // 释放 Activity 这一端的共享所有权（worker 端仍保活到其返回）。

  // 清空列表与错误文案；用 swap 释放 vector/string 的 capacity, 不只是 size=0。
  //   cloudItems 在 replace 路径含 status==1 的已下载项, 这些字符串不再需要。
  //   pendingItems_ 已被 std::move 给 CloudBookDownloadActivity 构造函数, 这里仅释放其残余 capacity。
  cloudItems.clear();
  std::vector<CloudFileItem>().swap(cloudItems);
  pendingItems_.clear();
  std::vector<CloudFileItem>().swap(pendingItems_);
  errorMessage.clear();
  std::string().swap(errorMessage);

  const size_t freeAfter = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  const size_t largestAfter = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  LOG_INF("HEAP", "[phonepush:onExit] free %uKB->%uKB largest %uKB->%uKB", (unsigned)(freeBefore / 1024),
          (unsigned)(freeAfter / 1024), (unsigned)(largestBefore / 1024), (unsigned)(largestAfter / 1024));
}

// ===========================================================================
// 异步加载（云端列表在 worker 线程里完成"连网 + 拉取"，见 loadCloudListTrampoline）
// ===========================================================================

// 【作用】在 detached pthread 里拉取云端列表；由 onEnter 一次性调用，worker 内部自行完成
//         "Wi-Fi 连接 → getDeviceId → getCloudList → 关射频"全流程（见 loadCloudListTrampoline）。
//         HTTPS/TLS 必须跑在 pthread 或 Arduino loopTask（放 raw-FreeRTOS 任务会触发 lwIP pthread-local-storage
//         崩溃），故连网+拉取都在 worker 内做，loop 全程不碰 Wi-Fi。
//         【关键·线程安全】Wi-Fi 凭据读取(WIFI_STORE.load, 走 NVS)必须在【主线程】(本函数)完成，
//         解析出 ssid/password 拷入 ctx，worker 只读、绝不碰任何持久化存储——避免后台线程碰 SD/NVS 引发
//         LoadStoreAlignment 崩溃(见 2026-08-13 崩溃日志: 本设备 SD 卡偶发 0x107 超时)。
// 【入参】无。【返回值】无。
void PhonePushActivity::startCloudListLoad() {
  LOG_DBG(TAG, "startCloudListLoad");
  // [2026-09-15 NO_MEM 修复] 在派发 Wi-Fi worker(其内部 esp_wifi_init 需~50KB 连续 DRAM)之前, 先释放差分基准帧
  //   缓冲 _prevFb(~52KB), 给 TLS 握手腾出连续空间。原逻辑延迟 1500ms 在 loop() 才释放, 而 Wi-Fi 在 onEnter 此刻已
  //   立即启动 -> 首轮 esp_wifi_init 在 free=22.2KB/largest=6.9KB 下必 ESP_ERR_NO_MEM(日志[159002]); 提前释放后
  //   largest 顶到~59KB, 握手可正常进行。幂等: prevFbReleased_ 已置位则跳过; onExit 统一
  //   ensurePrevFrameBuffer()+forceSoftClearNext() 恢复, render() 释放期间重绘会经 ensurePrevFrameBuffer 重建。
  //   此处位于 requestUpdateAndWait()/requestUpdate() 画完"获取列表中"首帧之后, 释放不会打断首帧上屏。
  if (!prevFbReleased_) {
    display.releasePrevFrameBuffer();
    prevFbReleased_ = true;
  }
  // 作用: 进入本界面即取消任何待执行的延迟关闭(见 WifiReconnect 的 keep-alive 说明)——
  //   从别的界面退回/秒级再进时, 之前排定的 WiFi 延迟关闭被撤销, 射频保持开启, 避免"立刻又关又开"。
  wifiRequestActive();
  if (loadPending_) return;  // 已有加载已派发到 TaskWorker, 不重复派发
  LOG_DBG(TAG, "startCloudListLoad start");

  // 作用: 起一个 detached pthread，在 TLS 安全的 pthread 上下文里异步拉取云端列表，不阻塞 UI 线程（loopTask）。
  //       列表较大时同步拉取会冻屏数百毫秒~数秒，故改为后台加载、loop() 里 adoptLoadedItems() 收结果。
  std::shared_ptr<CloudLoadCtx> ctx = std::make_shared<CloudLoadCtx>();
  loadCtx_ = ctx;  // Activity 与 worker 各持一份 shared_ptr，ctx 在两边都释放后才真正析构。

  // ── 主线程解析 Wi-Fi 凭据(唯一允许碰 SD 卡的地方)──────────────────────────
  // 作用: WIFI_STORE.load() 从 NVS(内部 flash, 不依赖 SD 卡)重新载入已存凭据到内存单例。
  //   必须在主线程做(不在 worker 内), 由本函数解析出 ssid/password 拷入 ctx, worker 只读、不碰存储。
  WIFI_STORE.load();
  const std::string& lastSsid = WIFI_STORE.getLastConnectedSsid();
  const WifiCredential* cred = nullptr;
  LOG_DBG(TAG, "startCloudListLoad lastSsid:%s", lastSsid.c_str());
  if (!lastSsid.empty()) {
    cred = WIFI_STORE.findCredential(lastSsid);  // 优先用"上次连过的 SSID"
  }
  if (!cred) {
    const auto& all = WIFI_STORE.getCredentials();
    if (!all.empty()) cred = &all.front();  // 退而取凭据列表里第一个
  }
  if (cred) {
    // 把明文凭据按值拷入 ctx, worker 之后只读, 不再触碰 SD 卡。
    ctx->ssid = cred->ssid;
    ctx->password = cred->password;
    ctx->hasCred = true;
    LOG_DBG(TAG, "startCloudListLoad resolved cred ssid:%s", cred->ssid.c_str());
  }

  // 把 shared_ptr 搬到堆上通过 void* 传给 worker（void* 不能直传 shared_ptr）。
  auto* holder = new std::shared_ptr<CloudLoadCtx>(ctx);
  // 改[2026-08 TaskWorker]: 不再运行时 pthread_create(堆碎片会导致 rc=12), 改为提交到开机常驻的 TaskWorker 线程。
  //   队列满则退回原失败兜底(同步加载, 保证功能可用)。
  loadPending_ = true;
  if (!TaskWorker::instance().submit(std::bind(&PhonePushActivity::loadCloudListTrampoline, holder))) {
    LOG_ERR(TAG, "cloud list loader TaskWorker submit failed; fallback to sync load");
    delete holder;
    loadCtx_.reset();
    loadPending_ = false;
    requestUpdate();
  }
}

// 【作用】[2026-10-09 失败态"重试"] ERROR 态按下确认键(底部提示 tr(STR_RETRY))时调用:
//         把界面复位到与 onEnter 完全同款的"全新加载态", 再走一次 startCloudListLoad() ——
//         重新连一次 Wi-Fi(connectSavedWifiBlocking, 单轮 30s)并重新拉云端列表, 用户不必退出再重进。
//         【为什么必须逐项复位】
//           · loadPending_ = false  —— 首轮加载跑完它保持 true, 不复位会被 startCloudListLoad() 的
//             `if (loadPending_) return` 闸门直接拦掉, 刷新永远派发不出去;
//           · loadAdopted_ = false  —— 首轮已置 true, 不复位 adoptLoadedItems() 会拒绝采用新结果;
//           · loadCtx_.reset()      —— 丢弃旧加载上下文(worker 若仍持有副本, 由其 shared_ptr 保活到返回, 无悬空),
//             顺便让复位后到新 ctx 建立前的这几帧 adoptLoadedItems() 因 !loadCtx_ 直接跳过。
// 【入参】无。
// 【返回值】无(state 复位为 LOADING, 且已 requestUpdate() 画出一帧"获取列表中"再派发 worker)。
void PhonePushActivity::reloadCloudList() {
  LOG_INF(TAG, "retry cloud list load (was ERROR: %s)", errorMessage.c_str());
  selectedIndex = 0;
  cloudItems.clear();
  pendingItems_.clear();
  errorMessage.clear();
  canRetry_ = false;   // 新一轮开始前清掉: 本轮若再失败, 由 adoptLoadedItems 重新置 true
  state = State::LOADING;
  loadAdopted_ = false;
  loadCtx_.reset();
  loadPending_ = false;
  enterMs_ = millis();  // 与 onEnter/onDownloadActivityResult 同款: 记本轮首帧时刻(_prevFb 释放在
                        // startCloudListLoad() 开头统一完成, 此处仅保留历史计时语义)
  requestUpdate();      // 先画一帧"获取列表中"(LOADING), 再由 worker 后台重连 + 拉取
  startCloudListLoad();
}

// ===========================================================================
// 数据加载与解析
// ===========================================================================

// 【作用】worker 线程主函数（在 detached pthread 里运行）。
//         通过 shared_ptr 持有 CloudLoadCtx，调用 ReaderApi::getCloudList 拉取并流式解析云端列表，
//         完成后在锁内把结果写入 ctx->items 并置 ready=true。绝不引用 this，Activity 销毁也安全。
// 【入参】arg — std::shared_ptr<CloudLoadCtx>*（堆上）；函数取得后持有共享所有权直到返回。
// 【返回值】nullptr。
void* PhonePushActivity::loadCloudListTrampoline(void* arg) {
  LOG_DBG(TAG, "loadCloudListTrampoline");
  // 作用: 接管堆上的 shared_ptr<CloudLoadCtx>，保证 ctx 在 worker 运行期间不被释放。
  std::unique_ptr<std::shared_ptr<CloudLoadCtx>> holder(reinterpret_cast<std::shared_ptr<CloudLoadCtx>*>(arg));
  std::shared_ptr<CloudLoadCtx> ctx = std::move(*holder);

  // ── 0. 网络检测 + 连接（凭据已由主线程在 startCloudListLoad 解析进 ctx, 此处只读, 不碰 SD 卡）──
  //   无凭据 → 直接置 noWifi 让 UI 提示"请先连接 Wi-Fi", 不打开射频。
  //   有凭据 → connectSavedWifiBlocking(ssid,password,...) 阻塞连上(扫描先行确认 AP 在范围 + setAutoReconnect(false)
  //        防掉线忙轮询饿死 IDLE0 → task_wdt); 连不上(AP 不在范围/认证失败/超时) → 置 wifiConnectFailed 并关射频返回。
  //   【关键】本 worker 绝不调用 WIFI_STORE.load()(凭据由主线程从 NVS 解析好传入, worker 不碰任何持久化存储, 避免并发 →
  //   LoadStoreAlignment 崩溃)。
  if (!ctx->hasCred) {
    LOG_INF(TAG, "cloud list: no saved Wi-Fi credential, prompt user to connect");
    {
      std::lock_guard<std::mutex> lk(ctx->mtx);
      ctx->noWifi = true;
      ctx->ready = true;
    }
    return nullptr;
  }
  // 作用: connectSavedWifiBlocking(ssid, password, tag, timeoutMs) -> bool（见 WifiReconnect.cpp 新重载）：
  //   重新拉起 STA 协议栈 → 扫描确认 SSID 可见 → setAutoReconnect(false) → 非阻塞 begin →
  //   阻塞轮询直到 WL_CONNECTED 且拿到非 0 IP; 期间 delay(200)+yield()+resetTaskWatchdogIfSubscribed()
  //   喂看门狗。凭据由主线程解析好传入, 本函数不读 SD 卡。返回 true=已真正连上。
  //   [2026-10-09] 时长: 这里传 20000, 但函数内单轮预算有 30000ms 下限(kMinAttemptBudgetMs)且不重试,
  //   实际是"一轮耐心等满 30s 才判失败"(中途绝不 WiFi.disconnect() 打断在途的握手/DHCP)。
  const bool wifiOn = connectSavedWifiBlocking(ctx->ssid, ctx->password, TAG, 20000);
  if (!wifiOn) {
    LOG_ERR(TAG, "cloud list: Wi-Fi connect failed/timeout, cannot load");
    wifiScheduleDeferredOff(kWifiDeferMs);  // 连接失败: 延迟关射频(宽限期内重试可省一次重连)
    {
      std::lock_guard<std::mutex> lk(ctx->mtx);
      ctx->wifiConnectFailed = true;
      ctx->ready = true;
    }
    return nullptr;
  }

  // ── 1. 取 deviceId：为空即失败，最多重试 3 次 ──
  // 作用: ReaderApi::getDeviceId(serial) -> std::string（空串=失败/未解析出 id）。
  //       其内部 static 仅缓存"非空"结果，故每次重调都会真正重新发起 HTTPS 请求。
  HttpDownloader::logHeapStatus("phonepush:beforeDeviceId");
  constexpr int kDeviceIdMaxRetry = 3;
  std::string deviceId;
  for (int attempt = 1; attempt <= kDeviceIdMaxRetry; ++attempt) {
    deviceId = ReaderApi::getDeviceId(DeviceUtils::getSerialNumber());
    if (!deviceId.empty() && deviceId != "-1") break;
    LOG_ERR(TAG, "getDeviceId empty (attempt %d/%d), retrying...", attempt, kDeviceIdMaxRetry);
    if (attempt < kDeviceIdMaxRetry) vTaskDelay(pdMS_TO_TICKS(1000));  // 间隔 1s 再试, 让网络栈回收
  }
  if (deviceId.empty() || deviceId == "-1") {
    // 5 次仍失败(空串或 "-1"=设备未绑定): 置致命失败(线程退出, UI 提示"Please bind device first"且不再重试)。
    LOG_ERR(TAG, "getDeviceId failed after %d attempts (empty or -1, device not bound)", kDeviceIdMaxRetry);
    wifiScheduleDeferredOff(kWifiDeferMs);  // getDeviceId 失败: 延迟关射频(宽限期内重试可省一次重连)
    // 【2026-08-25 泄漏修补】失败提前返回也要关连接池: 池里可能存着【前一会话】遗留的 keep-alive
    //   TLS 连接(如上次下载会话 setTaskFinish 缓存的, ~13KB DRAM)——原代码只在成功路径 close,
    //   失败路径一直不关 → free 持续少 ~13KB 直到某次成功拉列表才被顺带回收。本 worker 即将退出,
    //   关掉不影响任何在途请求(网络任务全在 TaskWorker 单线程串行, 无并发使用者)。
    HttpDownloader::closeCachedConnections();
    {
      std::lock_guard<std::mutex> lk(ctx->mtx);
      ctx->ok = false;
      ctx->fatal = true;
      ctx->noDeviceId = true;
      ctx->ready = true;
    }
    return nullptr;
  }

  // ── 2. 拉云端列表：最多重试 3 次 ──
  // 作用: ReaderApi::getCloudList(uid, out) -> bool，流式拉取云端列表并解析为 CloudFileItem 向量。
  //       内部逐块接收响应体、增量解析每个 data[] 元素，不缓存整包响应体（规避 DRAM OOM）。
  constexpr int kCloudListMaxRetry = 3;
  std::vector<CloudFileItem> list;
  bool ok = false;
  for (int attempt = 1; attempt <= kCloudListMaxRetry; ++attempt) {
    ok = ReaderApi::getCloudList(deviceId, list);
    if (ok) break;
    LOG_ERR(TAG, "getCloudList failed (attempt %d/%d), retrying...", attempt, kCloudListMaxRetry);
    if (attempt < kCloudListMaxRetry) vTaskDelay(pdMS_TO_TICKS(1000));
  }
  if (!ok) {
    // 3 次仍失败：与 getDeviceId 失败同处理(致命失败, 线程退出)。
    LOG_ERR(TAG, "getCloudList failed after %d attempts", kCloudListMaxRetry);
    wifiScheduleDeferredOff(kWifiDeferMs);  // getCloudList 失败: 延迟关射频(宽限期内重试可省一次重连)
    // 【2026-08-25 泄漏修补】同上: 失败提前返回也要关连接池(本周期 getDeviceId 成功时已缓存 1 条
    //   TLS 连接, 不关就一直占 ~13KB DRAM 直到下次成功拉列表才回收)。
    HttpDownloader::closeCachedConnections();
    {
      std::lock_guard<std::mutex> lk(ctx->mtx);
      ctx->ok = false;
      ctx->fatal = true;
      ctx->ready = true;
    }
    return nullptr;
  }

  LOG_DBG(TAG, "cloud list worker done, ok:%d, count:%d", ok, (int)list.size());
  HttpDownloader::logHeapStatus("phonepush:afterCloudList");

  // 【2026-08-14 内存回收】getCloudList 已彻底完成, PhonePush 不会再请求 read.ai-calendar.cn,
  //   立即关闭并释放其缓存的 keep-alive HTTPS 连接(wolfSSL 上下文 ~16~32KB DRAM)。这条连接对
  //   紧接着的 CloudBookDownload 下载(gutenberg.org, 不同 host)无用; 放着只会占 DRAM + 加剧碎片,
  //   拖累下载期 largest 块(实测可掉到 9.9KB)。回收后给下载腾出连续大块。
  HttpDownloader::closeCachedConnections();
  HttpDownloader::logHeapStatus("phonepush:afterCloseCache");

  // 是否有待下载项(status==0): 有则本 worker【不关射频】, 让紧接着的 CloudBookDownload 直接复用
  //   已建好的连接(避免刚 WIFI_OFF 又 WIFI_STA 的 STOP 状态竞态 0x3014, 还省一次扫描+重连);
  //   无待下载项(纯浏览已下载列表)才关。须在下方 std::move(list) 之前扫描。
  bool hasPendingDownload = false;
  for (const auto& it : list) {
    if (it.status == 0) {
      hasPendingDownload = true;
      break;
    }
  }

  {
    // 作用: 锁内写入结果并置 ready，UI 线程 adoptLoadedItems() 也在同一把锁里读，无竞态。
    std::lock_guard<std::mutex> lk(ctx->mtx);
    ctx->deviceId = deviceId;
    ctx->items = std::move(list);
    ctx->ok = ok;
    ctx->ready = true;
  }

  // [STACK 测算] 采样本 pthread 的栈高水位（FreeRTOS 记录的历史最小剩余栈字节数）。
  //   高水位越小，说明栈用得越满；峰值已用 ≈ 配置栈大小 - 高水位剩余。
  //   最终栈大小建议 = 峰值已用 + 2~4KB 安全余量（覆盖 TLS 不同握手路径的波动）。
  //   触发一次真实云端列表拉取（会走 wolfSSL/HTTPS 握手，栈最深）后看串口日志 [STACK] 行。
  // {
  //   const size_t hwm_bytes = static_cast<size_t>(uxTaskGetStackHighWaterMark2(nullptr));
  //   const size_t cfg_bytes = 16 * 1024;  // 与 pthread_attr_setstacksize(&attr, 16 * 1024) 保持一致
  //   const size_t used_bytes = cfg_bytes > hwm_bytes ? cfg_bytes - hwm_bytes : 0;
  //   LOG_INF(TAG, "[STACK] CloudList pthread: cfg=%u B, free(HWM)=%u B, peak used≈%u B",
  //           (unsigned)cfg_bytes, (unsigned)hwm_bytes, (unsigned)used_bytes);
  // }

  // ── 3. 全流程结束的射频处理 ──
  //   有待下载项(status==0) → 【不关射频】: 紧接着 CloudBookDownload 会复用本连接(其 worker 结束时自关),
  //     避免刚 WIFI_OFF 又 WIFI_STA 的 STOP 状态竞态(0x3014) + 省一次扫描重连。
  //   无待下载项(纯浏览已下载列表) → 关射频省电, 停 wifi 任务(根除空闲忙轮询 → task_wdt: CPU 0: wifi)。
  //   (若本界面被取消且有待下载项, UI 不会路由到下载; onExit 的 WiFi.mode(WIFI_OFF) 兜底关射频, 不泄漏。)
  if (!hasPendingDownload) wifiScheduleDeferredOff(kWifiDeferMs);  // 无待下载: 延迟关射频(纯浏览退出后宽限期内可免重连)

  return nullptr;
}

// 【作用】删除云端记录的 worker 线程主函数（在 detached pthread 里运行）。
//         取 device_id(ReaderApi::getDeviceId(serial))，再拼 Http::DELETECLOUDITEM?device_id=...&ids=...
//         调用 HttpDownloader::fetchUrl 删除服务器上的云端记录。完成后在锁内置 done/success。
//         绝不引用 this，Activity 销毁也安全；HTTPS/TLS 必须跑在 pthread/loopTask（放 raw-FreeRTOS 任务会
//         LoadProhibited），故由 TaskWorker 调度。参考 loadCloudListTrampoline 的同构实现。
// 【入参】arg — std::shared_ptr<DeleteCloudCtx>*（堆上）；函数取得后持有共享所有权直到返回。
// 【返回值】nullptr。
void* PhonePushActivity::deleteCloudItemTrampoline(void* arg) {
  // 作用: 接管堆上的 shared_ptr<DeleteCloudCtx>，保证 ctx 在 worker 运行期间不被释放。
  std::unique_ptr<std::shared_ptr<DeleteCloudCtx>> holder(reinterpret_cast<std::shared_ptr<DeleteCloudCtx>*>(arg));
  std::shared_ptr<DeleteCloudCtx> ctx = std::move(*holder);

  // ── 0. 网络检测 + 连接(凭据已由主线程在 startDeleteCloudItem 解析进 ctx, 此处只读, 不碰 SD 卡)──
  //   【2026-09-15 根因修复】原实现【从不连 Wi-Fi】: 云端列表加载完毕后射频已被 loadCloudListTrampoline
  //   在无待下载项分支关掉, 此处直接 fetchUrl 会因 "network down (WiFi.status=254, localIP=0.0.0.0)"
  //   而失败。现参照 loadCloudListTrampoline 同范式在此先连网。
  //   无凭据 → 置 noWifi 让 UI 提示"请先连接 Wi-Fi", 不打开射频;
  //   有凭据 → connectSavedWifiBlocking(ssid,password,...) 阻塞连上; 连不上 → 置 wifiConnectFailed 并关射频返回。
  //   本 worker 绝不调用 WIFI_STORE.load()(凭据由主线程从 NVS 解析好传入, worker 不碰任何持久化存储, 避免并发 →
  //   LoadStoreAlignment 崩溃)。
  if (!ctx->hasCred) {
    LOG_INF(TAG, "deleteCloudItem: no saved Wi-Fi credential, prompt user to connect");
    {
      std::lock_guard<std::mutex> lk(ctx->mtx);
      ctx->noWifi = true;
      ctx->done = true;
      ctx->success = false;
    }
    return nullptr;
  }
  // 作用: connectSavedWifiBlocking(ssid, password, tag, timeoutMs) -> bool：重新拉起 STA 协议栈 → 扫描确认
  //   SSID 可见 → setAutoReconnect(false) → 非阻塞 begin → 阻塞轮询直到 WL_CONNECTED 且拿到非 0 IP;
  //   期间 delay(200)+yield()+resetTaskWatchdogIfSubscribed() 喂看门狗。凭据由主线程解析好传入, 本函数不读 SD 卡。
  //   [2026-10-09] 实际等待上限 = 30s(单轮预算下限 kMinAttemptBudgetMs), 传 20000 会被抬到 30000。
  //   返回 true=已真正连上。
  const bool wifiOn = connectSavedWifiBlocking(ctx->ssid, ctx->password, TAG, 20000);
  if (!wifiOn) {
    LOG_ERR(TAG, "deleteCloudItem: Wi-Fi connect failed/timeout, cannot delete");
    wifiScheduleDeferredOff(kWifiDeferMs);  // 连接失败: 延迟关射频(宽限期内重试可省一次重连)
    HttpDownloader::closeCachedConnections();  // 失败提前返回也关连接池, 避免 TLS 连接泄漏占 ~13KB DRAM
    {
      std::lock_guard<std::mutex> lk(ctx->mtx);
      ctx->wifiConnectFailed = true;
      ctx->done = true;
      ctx->success = false;
    }
    return nullptr;
  }

  // 1) 取 device_id：为空("")或 "-1"(设备未绑定) 视为失败, 直接置 done=false 返回。
  //    作用: ReaderApi::getDeviceId(serial) -> std::string&(内部 static 仅缓存非空结果, 每次重调会重新发起请求)。
  std::string deviceId = ReaderApi::getDeviceId(ctx->serial);
  if (deviceId.empty() || deviceId == "-1") {
    LOG_ERR(TAG, "deleteCloudItem: getDeviceId empty/-1, abort");
    wifiScheduleDeferredOff(kWifiDeferMs);  // getDeviceId 失败: 延迟关射频
    HttpDownloader::closeCachedConnections();  // 失败提前返回也关连接池, 避免 TLS 连接泄漏
    std::lock_guard<std::mutex> lk(ctx->mtx);
    ctx->done = true;
    ctx->success = false;
    return nullptr;
  }

  // 2) 调 deleteAppCloudList：device_id + ids 都做严格百分号编码(ids 为纯数字串, 编码无害且一致)。
  //    作用: UrlUtils::encodeQueryParam(v) -> std::string，转义空格/'/"/&/=/#/? 等不安全字符。
  const std::string encDevice = UrlUtils::encodeQueryParam(deviceId);
  const std::string encIds = UrlUtils::encodeQueryParam(ctx->ids);
  const std::string url = Http::DELETECLOUDITEM + "?device_id=" + encDevice + "&ids=" + encIds;
  LOG_DBG(TAG, "deleteCloudItem url:%s", url.c_str());
  // 作用: HttpDownloader::fetchUrl(url, out, user, pwd, useCache=false) -> bool, 发送 GET 并把【接口返回的 JSON 响应体】写入 out。
  std::string result, u, p;
  const bool ok = HttpDownloader::fetchUrl(url, result, u, p, false);
  // 【2026-09-15 需求】把接口返回的 JSON 打到日志: 无论成功失败都打印完整响应体(成功时为接口 JSON,
  //   失败时为空串则佐证"接口无返回/网络错")。result 即 fetchUrl 写入的响应体(JSON)。
  LOG_INF(TAG, "deleteCloudItem API response json:%s ok:%d", result.c_str(), ok);
  if (!ok) {
    LOG_ERR(TAG, "deleteCloudItem: record delete failed id=%s (api response:%s)", ctx->ids.c_str(), result.c_str());
  }

  // 删除动作完成, 关闭/延迟关闭射频 + 回收 TLS 连接池(见 loadCloudListTrampoline 同款内存回收)。
  wifiScheduleDeferredOff(kWifiDeferMs);
  HttpDownloader::closeCachedConnections();

  std::lock_guard<std::mutex> lk(ctx->mtx);
  ctx->done = true;
  ctx->success = ok;
  return nullptr;
}

// 【作用】UI 线程在 loop() 每帧调用：若云端列表 worker 已完成且未被取消，把结果搬到 cloudItems，
//         按 item.status 拆分：status==1(已下载)留本界面列表；status==0(未下载)整体传给
//         CloudBookDownloadActivity 由其单线程 for 循环顺序下载 + 自管 SD 持久化记录/续传
//         （不再经 DownloadQueue / DownloadScheduler）。全程在锁内读取 ctx 字段；写完 cloudItems 后
//         才 requestUpdate()，render 读到的是一致状态。
// 【入参】无。
// 【返回值】bool —— true=本帧已触发界面临跳转(startActivityForResult)，loop 应直接 return 避免重复打开。
bool PhonePushActivity::adoptLoadedItems() {
  if (loadAdopted_ || !loadCtx_) return false;  // 已采用或无加载上下文：直接返回。
  std::lock_guard<std::mutex> lk(loadCtx_->mtx);
  if (!loadCtx_->ready) return false;  // worker 还没完成：本帧不做事。
  if (loadCtx_->cancelled) {           // Activity 已退出：丢弃结果，避免搬迁到已无用的界面。
    loadAdopted_ = true;
    return false;
  }
  loadAdopted_ = true;

  // Wi-Fi 阶段结论优先于数据结果: 无凭据/连不上 → 直接转 ERROR 提示, 不再往下拆列表。
  if (loadCtx_->noWifi) {
    state = State::ERROR;
    canRetry_ = false;  // 没有任何已存凭据: 重试无意义(重跑也不会凭空多出密码), 必须先去配网 → 只显示 Back
    errorMessage = tr(STR_PHONE_PUSH_NO_WIFI);  // "请先连接 Wi-Fi"
    LOG_INF(TAG, "cloud list adopt: no Wi-Fi credential, prompt to connect (no retry)");
    requestUpdate();
    return false;
  }
  if (loadCtx_->wifiConnectFailed) {
    state = State::ERROR;
    canRetry_ = true;  // [2026-10-09] Wi-Fi 连不上(AP 不在范围/认证失败/30s 超时): 允许确认键重试一次完整连网+拉取
    errorMessage = tr(STR_WIFI_CONNECT_FAILED);  // "连接失败"
    LOG_ERR(TAG, "cloud list adopt: Wi-Fi connect failed (retry available)");
    requestUpdate();
    return false;
  }

  // 设备未绑定(getDeviceId 取回空串或 "-1"): 居中提示"Please bind device first", 不再往下拉列表。
  if (loadCtx_->noDeviceId) {
    state = State::ERROR;
    canRetry_ = true;  // [2026-10-09] 用户在手机上完成绑定后按"重试"即可直接拿到 deviceId, 无需退出重进
    errorMessage = tr(STR_PLEASE_BIND_FIRST);  // 设备未绑定: 走 i18n, zh/jp 用户也能看到本地化提示
    LOG_INF(TAG, "cloud list adopt: device not bound (empty/-1 deviceId)");
    requestUpdate();
    return false;
  }

  const bool ok = loadCtx_->ok;
  const bool fatal = loadCtx_->fatal;                           // 重试耗尽: 显示特定提示(获取列表失败请重试)
  std::vector<CloudFileItem> all = std::move(loadCtx_->items);  // 锁内搬走，之后 ctx->items 为空，不影响。
  if (!ok) {
    state = State::ERROR;
    canRetry_ = true;  // [2026-10-09] 云端请求失败(重试耗尽/HTTP 错): 确认键可重跑一轮"连网 + 拉取"
    // 致命失败(重试耗尽)用特定文案; 其它失败用通用文案。
    errorMessage = fatal ? tr(STR_PHONE_PUSH_LIST_FAILED) : tr(STR_PHONE_PUSH_ERROR);
    LOG_ERR(TAG, "cloud list request failed%s", fatal ? " (retry exhausted)" : "");
    requestUpdate();
    return false;
  }

  // 按 status 拆分: 1=已下载(留本界面列表), 0=未下载(整体传给下载界面顺序下载)。
  for (auto& it : all) {
    if (it.status == 1)
      cloudItems.push_back(std::move(it));  // 已下载 -> 本界面列表
    else
      pendingItems_.push_back(std::move(it));  // 未下载 -> 待下载列表
  }

  if (!pendingItems_.empty()) {
    // 未下载项: 直接把 status==0 列表传给 CloudBookDownloadActivity,由其单线程 for 循环顺序下载并自管记录/续传,
    // 不再经 DownloadQueue / DownloadScheduler。
    // [2026-08-25 内存回收·push 改 replace] 本跳转点是"拉到列表立即转跳下载"的中转场景, PhonePush 留在
    //   栈底只会白占 DRAM(cloudItems 各项 name/url 字符串, 列表项多时可达几 KB),
    //   且无 PSRAM 板下载期堆极紧(实测 largest 仅 ~10KB)。改 replaceActivity 后 PhonePush 当场销毁
    //   (onExit 里已 clear cloudItems / reset loadCtx_), 内存全部让给下载;
    //   下载界面结束后栈已空 → 框架自动 goHome(), 用户从首页重进本页时 onEnter 会重新拉取列表,
    //   原 resultHandler 的"整轮成功自动刷新"语义由重进时的全新拉取自然覆盖。
    //   注: handleSelection(用户在列表里选中单项下载)仍走 startActivityForResult —— 用户正在浏览
    //   列表, 按返回应回到列表, 不必销毁。
    //   replaceActivity 在 Activity::loop() 调用栈内安全: 内部只置 pending(见 ActivityManager.cpp
    //   "Defer launch"分支), 由外层 ActivityManager::loop() 在本帧 loop 返回后才消费(先调 onExit 再销毁),
    //   无 use-after-free(与"切换重入铁律"一致)。
    LOG_INF(TAG, "routing %u undownloaded item(s) to CloudBookDownloadActivity (replace, PhonePush recycled)",
            (unsigned)pendingItems_.size());
    // [2026-09-14] 置交接标记: onExit 据此跳过 _prevFb 恢复(不再因 ensure 失败而 silentRestart),
    //   那 52KB 继续留给下载页的 TLS 握手; 显示正确性由切换后下载页首帧的 forceSoftClearNext(白刷全清)保证。
    handoffToDownload_ = true;
    // std::move(pendingItems_): 本 Activity 即将被销毁, 移动而非拷贝(构造函数按值接收 vector, 移动直达 items_)。
    activityManager.replaceActivity(
        std::make_unique<CloudBookDownloadActivity>(renderer, mappedInput, std::move(pendingItems_)));
    return true;  // 返回 true 告知 loop 已触发跳转,避免下方逻辑在同一帧重复处理。
  }

  state = cloudItems.empty() ? State::EMPTY : State::LIST;
  selectedIndex = 0;
  // 作用: requestUpdate() -> ActivityManager 置重绘标志并通知渲染任务；UI 线程内调用，线程安全。
  requestUpdate();
  return false;
}

// 【作用】从 CloudBookDownloadActivity 按Back返回时由框架回调(主任务上下文, 与 loop() 同线程):
//         若本轮下载整轮全部成功(doneCount==total 且 total>0), 主动重新拉取一次 getCloudList 刷新列表。
//         实现上等价于"重放 onEnter 的加载初始化": 复位全部列表/加载状态后重走 startCloudListLoad,
//         worker 后台重连 Wi-Fi → getDeviceId → getCloudList → adoptLoadedItems 采用新结果并重绘。
// 【入参】result — 子界面回传结果, 负载应为 CloudDownloadResult(doneCount/total)。
// 【返回值】无。
void PhonePushActivity::onDownloadActivityResult(const ActivityResult& result) {
  // 作用: std::get_if<CloudDownloadResult>(&result.data) -> const CloudDownloadResult*
  //       (variant 指针式取值, 负载类型不符时返回 nullptr, 不抛异常——ESP-IDF 关异常, 必须用 get_if 而非 get)。
  const CloudDownloadResult* dl = std::get_if<CloudDownloadResult>(&result.data);
  if (dl == nullptr) {
    LOG_DBG(TAG, "download result: no CloudDownloadResult payload, skip refresh");
    return;
  }
  // 有失败项/中途取消(doneCount != total)不刷新: 服务器仍会返回 status==0 的失败项, 刷新会触发
  // adoptLoadedItems 的"有 pending 项即自动跳回下载界面", 造成"按返回又被弹回"的死循环。
  if (dl->total <= 0 || dl->doneCount != dl->total) {
    LOG_DBG(TAG, "download result: %d/%d done, skip refresh", dl->doneCount, dl->total);
    return;
  }
  LOG_INF(TAG, "download finished (%d/%d), refresh cloud list once", dl->doneCount, dl->total);

  // ── 复位到与 onEnter 相同的"全新加载"状态, 再走一次 startCloudListLoad ──
  //   loadPending_ 必须复位 false: 首轮加载完成后它保持 true(仅在 onEnter/提交失败时复位),
  //   不复位会被 startCloudListLoad 的闸门 `if (loadPending_) return` 拦住, 刷新永远不派发。
  //   loadAdopted_ 复位 false 允许 adoptLoadedItems 再次采用新一轮 worker 的结果。
  //   loadCtx_.reset() 丢弃旧加载上下文(worker 若仍持有副本, 由其 shared_ptr 保活到返回, 无悬空)。
  selectedIndex = 0;
  cloudItems.clear();
  pendingItems_.clear();
  errorMessage.clear();
  state = State::LOADING;
  loadAdopted_ = false;
  loadCtx_.reset();
  loadPending_ = false;
  enterMs_ = millis();  // [2026-09-15 历史计时保留] 重拉路径记首帧时刻; _prevFb 释放已统一在 startCloudListLoad() 开头完成,
                        //   无需此处计时驱动 loop() 延迟释放。
  requestUpdate();      // 先画一帧"获取列表中"(LOADING), 再由 worker 后台重连 + 拉取
  startCloudListLoad();
}

// ===========================================================================
// 输入处理
// ===========================================================================

// 【作用】每帧轮询输入：Back 返回首页，方向键翻页/移动，长按 Confirm 弹菜单。
//   [2026-11-06 屏蔽] 短按 Confirm"打开选中文件"已暂时隐藏(用户指令), 见 :1020 释放沿分支注释;
//   触摸点击列表项仍可打开(handleListTouch Activated)。
// 【入参】无。
// 【返回值】无。
void PhonePushActivity::loop() {
  // 【2026-08-13 重构·最终版】Wi-Fi 识别/连接/关闭全部在 loadCloudListTrampoline worker 内完成；
  //   loop 不碰 Wi-Fi，只等 adoptLoadedItems() 收结果（noWifi/连失败/数据结果都在 worker 里定好）。
  //   [2026-09-15 NO_MEM 修复] _prevFb(~52KB) 已在 startCloudListLoad() 派发 Wi-Fi worker 之前释放,
  //   此处不再延迟释放(原 1500ms 延迟窗口会卡在 esp_wifi_init 之后, 导致首轮 NO_MEM)。

  if (adoptLoadedItems()) return;  // 把后台加载完成的结果搬到 cloudItems;若已触发跳转到下载界面,直接 return

  // [2026-09-15] 删除成功后延迟重载: pendingReload_ 置位且计时到点, 真正派发云端列表加载。
  //   非阻塞实现——adoptDeleteResult 成功分支只置位 + 记时(reloadAtMs_=now+800), 这里每帧比对 millis(),
  //   到点才 startCloudListLoad, 避免"刚删完立刻 getCloudList 拉到服务器尚未同步的旧数据"。期间 state=LOADING 显示"加载中"。
  if (pendingReload_ && millis() >= reloadAtMs_) {
    pendingReload_ = false;
    startCloudListLoad();   // 重新拉取云端列表并刷新(loadPending_ 已复位 false, 可正常派发)
  }

  // ── 长按菜单(删除记录 / 删除记录和文件 / 退出到主页) ──
  // 弹框激活: 输入全部交给 OptionPopup(选中/取消都由其内部维护 active 与回调), 不在主列表逻辑里处理;
  //   弹框关闭的那一帧(menuWasActive_ 仍为真)吞掉"关闭键的释放", 避免被当成短按 Confirm 误触发打开。
  if (menuPopup_.isActive()) {
    // 菜单是否在本帧因 Confirm 选中而关闭: handleInput 内 wasPressed(Confirm) 分支会 active=false
    // 并触发 onSelectCallback(option 0 = Delete Record)。记下"本帧 Confirm 按下已被菜单消费",
    // 其随后的松开沿由下方统一吞掉, 不再误触发 activateSelected 打开文件。
    const bool confirmPressedThisFrame = mappedInput.wasPressed(MappedInputManager::Button::Confirm);
    menuPopup_.handleInput(mappedInput, [this] { requestUpdate(); });
    if (confirmPressedThisFrame && !menuPopup_.isActive()) {
      menuConsumedConfirm_ = true;
    }
    menuWasActive_ = true;
    return;
  }
  if (menuWasActive_) {  // 弹框刚关闭的那一帧: 吞掉本帧, 防止关闭按键的释放被解释成短按打开
    menuWasActive_ = false;
    return;
  }

  // 删除云端记录(及可选本地文件)的异步结果回收: worker 完成后移除本地对应项并重绘。
  if (deleteCtx_ && adoptDeleteResult()) return;

  // ── [2026-10-09] ERROR 态"重试": 确认键重跑一轮"连网 + 拉取云端列表" ────────────
  //   仅在 canRetry_ 为真时响应 —— 该标志由 adoptLoadedItems() 在"Wi-Fi 连不上 / 设备未绑定 / 云端请求失败"
  //   三类可重试分支置 true; 而"无任何已存 Wi-Fi 凭据"(noWifi)置 false(重试救不回来, 必须先去配网),
  //   此时底部不显示重试提示, 按下也无效果, 与改动前一致。
  //   用 wasPressed(按下沿)而非 wasReleased: 错误页没有长按菜单(下方长按分支被 state != LIST 提前 return),
  //   按下即响应最跟手。
  if (state == State::ERROR && canRetry_ &&
      mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    reloadCloudList();  // 内部已完成 requestUpdate() + startCloudListLoad(), state 复位为 LOADING
    return;
  }

  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    // 作用: activityManager.goHome(HomeMenuItem::PHONE_PUSH) -> 回到首页并定位在 Phone Push 按钮。
    activityManager.goHome(HomeMenuItem::PHONE_PUSH);
    return;
  }

  if (state != State::LIST || cloudItems.empty()) {
    // 加载中/空态/错误态不需要方向键交互。
    return;
  }

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const int contentTop = metrics.topPadding + metrics.headerHeight + kTopBannerHeight + metrics.verticalSpacing;
  const int contentHeight = pageHeight - contentTop - kPaginationMargin - metrics.buttonHintsHeight;

  const int itemCount = static_cast<int>(cloudItems.size());
  // 【必须与 drawCloudList 同源】行步距用 cloudListRowStride()(按语言自适应), 不能写回固定 kCloudRowHeight,
  //   否则"触摸命中的行号 / 翻页步长"会与"实际画出来的行"错位(中文下步距更大时会点错行)。
  const int pageItems = std::max(kMinPageItems, contentHeight / cloudListRowStride());

  auto activateSelected = [this] { handleSelection(); };

  // 触摸/点击列表项
  switch (handleListTouch(selectedIndex, itemCount, contentTop, contentHeight, true)) {
    case ListTouchResult::Activated:
      activateSelected();
      return;
    case ListTouchResult::Consumed:
      return;
    case ListTouchResult::None:
      break;
  }

  // 确认键: 短按=按文件格式打开([2026-11-06 已屏蔽, 见 :1020]), 长按=弹出操作菜单。
  //   长按检测参考 RecentBooksActivity: 持续按住 Confirm 超过 LONG_PRESS_MS 即弹菜单; 短按(释放沿)打开。
  //   长按时本帧直接弹菜单并返回, 后续帧由上方 menuPopup_.isActive() 分支接管输入。
  constexpr unsigned long LONG_PRESS_MS = 1000UL;
  if (mappedInput.isPressed(MappedInputManager::Button::Confirm) && mappedInput.getHeldTime() >= LONG_PRESS_MS) {
    // [2026-09-15 修复] 菜单刚消费过一次 Confirm 按下(menuConsumedConfirm_ 仍为真)时, 合成键会保持
    //   isPressed(Confirm)=true 数帧, 期间 getHeldTime 取的是"上次真实 Confirm 按住的时长", 可能 >= LONG_PRESS_MS,
    //   从而误把"菜单已消费的这次按住"当成新的长按再弹一次菜单。此处排除, 避免重复弹框。
    if (!menuConsumedConfirm_) {
      showItemMenu();  // 弹菜单(原背景下叠加, 不另开 Activity)
      return;
    }
  }
#ifdef LONGCLICK
  // [2026-09-15 测试模式] -DLONGCLICK=1 仅用于测试: 只要定义了 LONGCLICK, Up/Down 短按(任意一帧 isPressed 成立)
  //   即弹出当前项操作菜单(删除记录 / 删除记录和文件 / 退出到主页), 无需长按。菜单打开后, Confirm 键由
  //   OptionPopup::handleInput (OptionPopup.h:98) 的 wasPressed(Confirm) 分支触发 onSelectCallback,
  //   即响应菜单所选功能(见 showItemMenu 的 onSelect lambda)。此分支与上方 Confirm 长按弹菜单并存、互不冲突。
  if (mappedInput.isPressed(MappedInputManager::Button::Up) ||
      mappedInput.isPressed(MappedInputManager::Button::Down)) {
    showItemMenu();  // 弹菜单(原背景下叠加, 不另开 Activity)
    return;
  }
#endif  // LONGCLICK
  // 短按 Confirm(释放沿): 原为"按文件格式打开当前项"。
  //   [2026-11-06 屏蔽] 确认键打开选中文件的功能暂时隐藏(用户指令): 释放沿不再触发 handleSelection()。
  //   触摸点击列表项的打开路径(handleListTouch Activated)未动; 长按弹菜单不受影响。
  //   [2026-09-15 修复] 菜单已消费 Confirm 的吞帧逻辑必须保留: 若 menuConsumedConfirm_ 不在释放沿复位,
  //   会永久残留 true, 导致下一次长按弹菜单被 :1000 的 !menuConsumedConfirm_ 检查误吞。
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (menuConsumedConfirm_) {
      menuConsumedConfirm_ = false;  // 吞掉"菜单已消费的 Confirm"的松开沿(保留复位, 防长按菜单失效)
      return;
    }
    // [2026-11-06 屏蔽] 恢复打开功能时取消下面两行注释即可。
    // activateSelected();
    return;
  }

  // 【上下左右四个方向键都能移动选中项】(需求: "支持上下左右按钮进行选择")
  //   buttonNavigator.onPrevious/onNext 监听的是逻辑按键 NavPrevious / NavNext，
  //   MappedInputManager::mapButton 把它们展开为：
  //     NavPrevious = Button::Up   || Button::Left   -> 本机 = 前面板"左"键 || 侧边"上"键 -> 上一项
  //     NavNext     = Button::Down || Button::Right  -> 本机 = 前面板"右"键 || 侧边"下"键 -> 下一项
  //   因此"上/左"= 上一项、"下/右"= 下一项，四个方向键均可用于选择；
  //   onPrevious/onNext 同时注册了"按下"与"长按连发"(ButtonNavigator::onPress + onContinuous)，长按可连续移动。
  //   选中项跨页时无需特殊处理：drawCloudList 用 pageStart = selectedIndex / pageItems * pageItems 自动翻页。
  buttonNavigator.onPrevious([this, itemCount] {
    if (selectedIndex > 0) {
      --selectedIndex;
      requestUpdate();
    }
  });
  buttonNavigator.onNext([this, itemCount] {
    if (selectedIndex + 1 < itemCount) {
      ++selectedIndex;
      requestUpdate();
    }
  });

  // 上下翻页（滑动手势也走这里，与方向键语义一致）
  // [2026-11-14 e39p1_touch] 滑动只翻【视口】, selectedIndex 保持不动(用户要求
  //   "滑到下一页, 原来选中的那一项仍是选中项")。保留本界面原有的"滑到底停住"
  //   钳制语义(不首尾环绕), 故不用 turnListPage() 而用 listPageStart()+setListScrollOffset()。
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
    const bool forward = (swipe == MappedInputManager::SwipeDir::Up);
    // 作用: listPageStart() —— 取当前显示页首项(滑动后是冻结视口, 未滑动时按选中项推导)。
    const int start = listPageStart(selectedIndex, pageItems);
    const int lastStart = ((itemCount - 1) / pageItems) * pageItems;
    // 作用: setListScrollOffset() —— 冻结新显示起点, 不改 selectedIndex; 选中项一变自动失效。
    const int nextStart = forward ? std::min(lastStart, start + pageItems) : std::max(0, start - pageItems);
    setListScrollOffset(nextStart, selectedIndex);
    requestUpdate();
    return;
  }
}

// 【作用】用户按"确认"或点击某一项时触发：在后台拉取图书详情并构建下载任务入队，
//         由 UI 线程 loop() 统一驱动"同一时间只下一个、完成自动下一个"。
// 【入参】无（使用当前 selectedIndex）。
// 【返回值】无。
void PhonePushActivity::handleSelection() {
  if (selectedIndex < 0 || selectedIndex >= static_cast<int>(cloudItems.size())) return;

  const auto& item = cloudItems[selectedIndex];
  LOG_DBG(TAG, "selected: id=%u name=%s type=%d type_id=%u status=%d", item.id, item.name.c_str(), item.type,
          item.type_id, item.status);

  // 已下载项(status==1): 取本地落盘路径, 用阅读器打开(用户需求: 选中后确认打开已下载图书)。
  //   local_path 由服务器 getCloudList 响应填充(见 ReaderApi.cpp 解析 obj["local_path"]),
  //   指向 SD 卡上已下载完成的文件路径(如 /cloud/<type_id>/<title>.txt)。
  if (item.status == 1) {
    // [2026-09-12 需求] 任意已下载项都"按文件格式打开": 书籍(.txt/.epub/.xtc/.mobi/.pdf)走对应阅读器,
    //   图片(.png/.jpg/.jpeg)走 ImageViewer, .bmp 走 BmpViewer —— 全部由 ActivityManager::goToReader 按
    //   扩展名自动分派(见 ReaderActivity::onEnter 的 isImageFile/isBmpFile 分支), 这里不再按 item.type 过滤图片类。
    // 打开前校验本地文件确实存在：服务器可能返回了 local_path，但卡上文件被删/换卡/下载残缺。
    // 作用: Storage.exists(path) -> bool，向 FATFS 查询该路径是否存在(不打开、开销小)。
    if (item.local_path.empty() || !Storage.exists(item.local_path.c_str())) {
      LOG_ERR(TAG, "open failed, file missing: id=%u path=%s", item.id, item.local_path.c_str());
      // 作用: GUI.drawPopup(renderer, msg) -> Rect，在屏幕中央叠加一个提示框并【自行刷新上屏】；
      //       故这里 delay 让用户看清后再 requestUpdate() 重绘整页列表(擦掉弹窗)。UI 文案按约定走 i18n。
      GUI.drawPopup(renderer, tr(STR_FILE_NOT_FOUND));
      delay(1200);
      requestUpdate();
      return;
    }
    // 作用: activityManager.goToReader(path, allowFastInitialRefresh) -> void
    //       用 ReaderActivity 打开指定路径文件(内部按扩展名分派 EPUB/TXT/XTC 阅读器), 替换当前 Activity。
    LOG_DBG(TAG, "open downloaded book: id=%u type=%u path=%s", item.id, item.type, item.local_path.c_str());
    activityManager.goToReader(item.local_path, /*allowFastInitialRefresh=*/false);
    return;
  }

  // 【2026-08-13 修复】此前此处若 Wi-Fi 未就绪, 会 attempt reconnect 却只弹"详情失败"就 return,
  // 既不启动下载、又因 post-load 已关射频而每次都走这条分支 -> 永远下不了。
  // 现改为: 直接把待下载项交给 CloudBookDownloadActivity, 由其在 worker 内自行按需联网
  // (connectSavedWifiBlocking: 先扫描确认 AP 在范围再 begin, 避免关联前忙轮询饿死 IDLE0),
  // 不再依赖本界面维持 Wi-Fi 连通。仅当根本没有任何已存凭据时, 才提示"请先连接 Wi-Fi"。
  WIFI_STORE.load();  // 主线程读 NVS, 无并发风险
  if (WIFI_STORE.getCredentials().empty()) {
    state = State::ERROR;
    canRetry_ = false;  // 无任何已存凭据: 不提供重试(需先配网), 底部只留 Back
    errorMessage = tr(STR_PHONE_PUSH_NO_WIFI);
    requestUpdate();
    return;
  }
  std::vector<CloudFileItem> single{item};
  // [2026-08-25] 与 adoptLoadedItems 的跳转点一致: 登记结果回调, 下载界面返回时按需刷新列表。
  startActivityForResult(std::make_unique<CloudBookDownloadActivity>(renderer, mappedInput, single),
                         [this](const ActivityResult& r) { onDownloadActivityResult(r); });
}

// ===========================================================================
// 长按菜单（删除记录 / 删除记录和文件 / 退出到主页）
// ===========================================================================

// 【作用】长按 Confirm 弹出操作菜单：删除记录 / 删除记录和文件 / 退出到主页。
//         菜单项用 i18n 字符串；选中回调按值捕获当前项快照(避免菜单打开期间列表变动导致悬空)。
//         弹框显示与输入交由 render()/loop() 的 menuPopup_ 分支处理(在原背景下叠加, 不另开 Activity)。
// 【入参】无（使用当前 selectedIndex）。【返回值】无。
void PhonePushActivity::showItemMenu() {
  if (selectedIndex < 0 || selectedIndex >= static_cast<int>(cloudItems.size())) return;
  const CloudFileItem item = cloudItems[selectedIndex];  // 按值捕获快照, 菜单期间内列表变动也安全

  // 选项顺序(与下方 onSelect 分支一一对应): 0=删除记录, 1=删除记录和文件, 2=退出到主页。
  const char* options[] = {
      tr(STR_DELETE_RECORD),
      tr(STR_DELETE_RECORD_AND_FILE),
      tr(STR_EXIT_TO_HOME),
  };
  // 作用: OptionPopup::show(title, options, count, currentIndex, onSelect) -> 激活模态弹框;
  //       选中/Confirm 触发 onSelect, Back/弹框外点击仅关闭弹框(不触发 onSelect)。
  menuPopup_.show(tr(STR_ITEM_MENU_TITLE), options, 3, 0, [this, item](int idx) {
    if (idx == 0) {
      startDeleteCloudItem(item, /*removeFile=*/false);  // 仅删除云端记录
    } else if (idx == 1) {
      startDeleteCloudItem(item, /*removeFile=*/true);  // 删除记录 + 本地文件
    } else if (idx == 2) {
      // 退出到主页(回到首页 Phone Push 入口)。
      activityManager.goHome(HomeMenuItem::PHONE_PUSH);
    }
  });
  requestUpdate();  // 触发一帧重绘以叠加弹框
}

// 【作用】启动"删除云端记录"后台任务(可选连带删除本地文件)。
//         先取同目录 bookId_<id> 标记里的 id 作为 ids(参考 ReaderApi::setBookProgress 获取 bookId 做法;
//         标记文件由 CloudBookDownloadActivity::createBookIdMarker 写入同目录), 缺失则回退 item.id。
//         随后提交到 TaskWorker 跑 getDeviceId + DELETECLOUDITEM；worker 完成后由 adoptDeleteResult 收结果。
// 【入参】item — 要操作的云端项；removeFile — 是否一并删除 local_path 本地文件。【返回值】无。
void PhonePushActivity::startDeleteCloudItem(const CloudFileItem& item, bool removeFile) {
  // 取 ids：同目录 bookId_<id> 标记文件里的 id；标记缺失(如图片类未建标记)则回退云端 item.id。
  const std::string bookDir = bookDirOfLocal(item.local_path);
  std::string ids = findBookIdMarkerLocal(bookDir);
  if (ids.empty()) ids = std::to_string(item.id);
  LOG_DBG(TAG, "startDeleteCloudItem: id=%u name=%s dir=%s markerIds=%s removeFile=%d", item.id, item.name.c_str(),
          bookDir.c_str(), ids.c_str(), removeFile);

  auto ctx = std::make_shared<DeleteCloudCtx>();
  ctx->serial = DeviceUtils::getSerialNumber();  // 设备序列号, 作 getDeviceId 入参
  ctx->ids = ids;                                // 要删除的云端记录 id
  ctx->removeFile = removeFile;                  // 是否连带删本地文件
  ctx->filePath = item.local_path;               // 本地文件路径(local_path)
  ctx->targetId = static_cast<int>(item.id);     // 完成后据此从 cloudItems 移除该项
  ctx->done = false;
  ctx->success = false;

  // ── 主线程解析 Wi-Fi 凭据(唯一允许碰 SD/NVS 的地方)──────────────────────────
  // 作用: WIFI_STORE.load() 从 NVS(内部 flash)重新载入已存凭据到内存单例; 必须在【主线程】做,
  //   由本函数解析出 ssid/password 拷入 ctx, worker 只读、不碰存储(后台线程碰持久化会与其他 SD 访问
  //   并发 → FATFS/堆损坏 → Guru Meditation LoadStoreAlignment 崩溃)。与 startCloudListLoad 同范式。
  WIFI_STORE.load();
  const std::string& lastSsid = WIFI_STORE.getLastConnectedSsid();
  const WifiCredential* cred = nullptr;
  LOG_DBG(TAG, "startDeleteCloudItem lastSsid:%s", lastSsid.c_str());
  if (!lastSsid.empty()) {
    cred = WIFI_STORE.findCredential(lastSsid);  // 优先用"上次连过的 SSID"
  }
  if (!cred) {
    const auto& all = WIFI_STORE.getCredentials();
    if (!all.empty()) cred = &all.front();  // 退而取凭据列表里第一个
  }
  if (cred) {
    // 把明文凭据按值拷入 ctx, worker 之后只读, 不再触碰 SD 卡。
    ctx->ssid = cred->ssid;
    ctx->password = cred->password;
    ctx->hasCred = true;
    LOG_DBG(TAG, "startDeleteCloudItem resolved cred ssid:%s", cred->ssid.c_str());
  }

  deleteCtx_ = ctx;  // Activity 与 worker 共享所有权

  // 【2026-09-15 需求】提交删除任务的同一时刻弹出"删除中..."遮罩对话框: 置 deleting_=true 并 requestUpdate,
  //   下一帧 render 会在列表之上叠加该对话框; 等 adoptDeleteResult 拿到结果后(成功/失败/无网络)再置 false 移除。
  deleting_ = true;
  requestUpdate();

  // 作用: 把 shared_ptr 搬到堆上通过 void* 传给 worker(与 loadCloudListTrampoline 同范式)。
  auto* holder = new std::shared_ptr<DeleteCloudCtx>(ctx);
  // 改[2026-08 TaskWorker]: 提交到开机常驻后台线程, 避免运行时 pthread_create 在堆碎片时 rc=12。
  //   队列满则退回失败兜底(弹提示, 不卡死)。
  if (!TaskWorker::instance().submit(std::bind(&PhonePushActivity::deleteCloudItemTrampoline, holder))) {
    LOG_ERR(TAG, "deleteCloudItem TaskWorker submit failed; abort delete");
    delete holder;
    deleteCtx_.reset();
    deleting_ = false;  // 提交失败: 移除"删除中..."对话框, 改弹失败提示
    // 作用: GUI.drawPopup(renderer, msg) -> Rect, 屏幕中央叠加提示框并自行刷新上屏; 稍后 requestUpdate 重绘列表。
    GUI.drawPopup(renderer, tr(STR_DELETE_FAILED));
    delay(1200);
    requestUpdate();
  }
}

// 【作用】UI 线程每帧调用：若删除 worker 已完成, 按结果移除本地 cloudItems 对应项(及可选本地文件), 并重绘。
//         与 adoptLoadedItems 同机制：worker 在锁内置 done/success, 本函数在锁内读, 写完 cloudItems 再 requestUpdate。
// 【入参】无。【返回值】bool —— true=本帧已处理删除结果(loop 应直接 return 避免重复处理)。
bool PhonePushActivity::adoptDeleteResult() {
  if (!deleteCtx_) return false;
  bool done = false, success = false, removeFile = false, noWifi = false, wifiConnectFailed = false;
  std::string filePath;
  int targetId = -1;
  {
  std::lock_guard<std::mutex> lk(deleteCtx_->mtx);
  if (!deleteCtx_->done) return false;  // worker 还没完成, 本帧不做事
  done = deleteCtx_->done;
  success = deleteCtx_->success;
  removeFile = deleteCtx_->removeFile;
  filePath = deleteCtx_->filePath;
  targetId = deleteCtx_->targetId;
  noWifi = deleteCtx_->noWifi;
  wifiConnectFailed = deleteCtx_->wifiConnectFailed;
}
  deleteCtx_.reset();  // 已读取结果, 回收上下文(worker 端仍保活到其返回, 无悬空)
  deleting_ = false;    // 关闭"删除中..."遮罩对话框(结果已回, 无论成败都移除)

  // Wi-Fi 阶段结论优先: 无凭据/连不上 → 居中提示对应文案, 不再走"删除失败"分支。
  if (noWifi) {
    LOG_INF(TAG, "deleteCloudItem adopt: no Wi-Fi credential, prompt to connect");
    GUI.drawPopup(renderer, tr(STR_PHONE_PUSH_NO_WIFI));  // "请先连接 Wi-Fi"
    delay(1200);
    requestUpdate();
    return true;
  }
  if (wifiConnectFailed) {
    LOG_ERR(TAG, "deleteCloudItem adopt: Wi-Fi connect failed");
    GUI.drawPopup(renderer, tr(STR_WIFI_CONNECT_FAILED));  // "连接失败"
    delay(1200);
    requestUpdate();
    return true;
  }

  if (success) {
    // 删除记录(及可选本地文件): 移除本地落盘内容。Storage.remove / removeDir 都在 UI 线程同步执行,
    //   此时无其它上下文并发访问该路径(render 只读内存中的 cloudItems), 安全。
    if (removeFile && !filePath.empty()) {
      // 【2026-09-15 需求】不再无脑只删单个文件: 先判定"上级文件夹名 == 文件名(去后缀)"——
      //   命中说明这个目录是这本书专属的(一本书一个目录的落盘布局), 需把整个目录一起删掉;
      //   否则目录里还混着别的书, 只删当前这一个文件。判定细节见 deleteTargetPathFor() 注释。
      // 作用: deleteTargetPathFor(filePath) -> std::string —— 返回应删除的路径(目录或文件本身)。
      const std::string deleteTarget = deleteTargetPathFor(filePath);
      if (deleteTarget != filePath) {
        // 作用: Storage.removeDir(path) -> bool —— 递归删除该目录及其内部全部条目(这本书的文件 +
        //   CloudBookDownloadActivity 写在同目录的 bookId_<id> 标记文件), 全部删完再 rmdir 该目录;
        //   成功返回 true。此处 UI 线程同步执行, 无其它上下文并发访问该路径(render 只读内存里的 cloudItems)。
        if (Storage.removeDir(deleteTarget.c_str())) {
          LOG_INF(TAG, "deleteCloudItem: removed folder (folder name == file stem): %s", deleteTarget.c_str());
        } else {
          // 整目录删除失败(句柄占用 / 卡只读 / 目录名异常) → 退回"只删这本书的文件"尽力清文件,
          //   避免"目录删不掉、文件也没删"的最差结果(可能残留一个空目录, 但不残留文件)。
          LOG_ERR(TAG, "deleteCloudItem: remove folder failed: %s, fallback to single file", deleteTarget.c_str());
          if (!Storage.remove(filePath.c_str())) {
            LOG_ERR(TAG, "deleteCloudItem: remove local file failed: %s", filePath.c_str());
          } else {
            LOG_INF(TAG, "deleteCloudItem: removed local file (folder delete failed): %s", filePath.c_str());
          }
        }
      } else if (!Storage.remove(filePath.c_str())) {
        LOG_ERR(TAG, "deleteCloudItem: remove local file failed: %s", filePath.c_str());
      } else {
        LOG_INF(TAG, "deleteCloudItem: removed local file: %s", filePath.c_str());
      }
    }
    LOG_INF(TAG, "deleteCloudItem: record deleted (file=%d) id=%d, will re-fetch cloud list after 800ms", removeFile, targetId);
    // 【2026-09-15 需求】删除成功后, 任务列表重新获取并刷新: 服务器是权威源, 重新拉取能保证与云端完全一致。
    //   但服务器删除有同步延迟——刚删完立刻 getCloudList 可能仍返回旧数据(被删项还在), 导致界面短暂显示已删条目。
    //   故此处【不立即】拉取: 先复位到"全新加载态"(与 onDownloadActivityResult 同款清场), 再置 pendingReload_ +
    //   reloadAtMs_=now+800, 由 loop() 计时到点(非阻塞, 不卡 UI / 不触发 task_wdt)再真正 startCloudListLoad。
    //   复位时 loadCtx_.reset(): 800ms 等待期间 adoptLoadedItems 因 !loadCtx_ 直接跳过, 不会把上一轮(含被删项)的
    //   结果重新采用 → 不会误显示旧数据; state=LOADING 期间界面显示"加载中"。
    selectedIndex = 0;        // 列表项变化, 选中项归零避免越界
    cloudItems.clear();        // 清旧列表(LOADING 态本就不绘制, 此处双保险防误显示已删项)
    pendingItems_.clear();     // 清待下载项
    errorMessage.clear();
    state = State::LOADING;    // 进入重新获取态: 显示加载中, 拉回后由 adoptLoadedItems 置 LIST/EMPTY/ERROR
    loadAdopted_ = false;     // 允许 adoptLoadedItems 再次采用新结果(上一轮已置 true)
    loadCtx_.reset();         // 丢弃旧加载上下文: 800ms 内 adoptLoadedItems 不会误用旧数据
    loadPending_ = false;     // 允许 startCloudListLoad 再次派发(上一轮仍为其 true)
    pendingReload_ = true;    // 标记"待延迟重载"
    reloadAtMs_ = millis() + 800;  // 800ms 后 loop() 真正派发 startCloudListLoad, 给服务器留出同步删除的时间
    requestUpdate();
  } else {
    LOG_ERR(TAG, "deleteCloudItem: record delete failed id=%d", targetId);
    // 作用: GUI.drawPopup(renderer, msg) -> Rect, 中央提示框自行刷新上屏; 稍后 requestUpdate 重绘列表。
    GUI.drawPopup(renderer, tr(STR_DELETE_FAILED));
    delay(1200);
    requestUpdate();
  }
  return true;
}

// 【作用】把整页(标题栏 / 顶部横幅 / 状态行 / 列表 / 底部提示)画进 frameBuffer, 但不推屏。
//         render() 在普通态直接 displayBuffer; 弹框激活时先叠加 menuPopup_.render(renderer) 再 HALF_REFRESH 保留背景。
// 【入参】无。【返回值】无。
void PhonePushActivity::drawPageContent() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();

  // ── 1. 标题栏 ─────────────────────────────────────────────────────────────
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_PHONE_PUSH_TITLE),
                 nullptr);

  // ── 2. 顶部云同步示意图横幅(phonepush.png) + 英文状态文本 + 分页 ──────────
  const int bannerTop = metrics.topPadding + metrics.headerHeight + 30;
  drawImageScaled(renderer, PhonePushBanner,
                  /*x=*/0, bannerTop,
                  /*srcW=*/764, /*srcH=*/288,  // 纯行优先字节维度(不旋转)
                  /*dstW=*/pageWidth, /*dstH=*/kBannerImgHeight);

  const int contentTop = bannerTop + kTopBannerHeight + metrics.verticalSpacing;
  const int contentHeight = pageHeight - contentTop - kPaginationMargin - metrics.buttonHintsHeight;
  const Rect listRect{0, contentTop, pageWidth, contentHeight};

  const int statusY = bannerTop + kBannerImgHeight;
  constexpr int kBannerTitleGap = 30;
  const int titleY = statusY + kBannerTitleGap;
  if (state == State::LIST || state == State::EMPTY) {
    constexpr int kStatusPad = 22;
    renderer.drawText(NOTOSERIF_14_FONT_ID, kStatusPad, titleY, tr(STR_PHONE_PUSH_CLOUD));
    if (state == State::LIST && !cloudItems.empty()) {
      // 分页指示必须与 drawCloudList / loop() 共用同一个自适应步距, 否则页码会与实际分页不符。
      const int pageItems = std::max(kMinPageItems, contentHeight / cloudListRowStride());
      // [2026-11-14] 页码按【当前显示视口】算(滑动翻页后选中项可能不在这一页)。
      const int currentPage = listPageStart(selectedIndex, pageItems) / pageItems + 1;
      const int totalPages = (static_cast<int>(cloudItems.size()) + pageItems - 1) / pageItems;
      if (totalPages > 1) {
        char pageBuf[32];
        snprintf(pageBuf, sizeof(pageBuf), "%d / %d", currentPage, totalPages);
        const int pageW = renderer.getTextWidth(UI_12_FONT_ID, pageBuf);
        renderer.drawText(UI_12_FONT_ID, pageWidth - kStatusPad - pageW, titleY, pageBuf);
      }
    }
  }

  // ── 3. 列表区（LOADING / ERROR / EMPTY / LIST 四种状态） ──────────────────
  if (state == State::LOADING) {
    renderer.drawCenteredText(NOTOSERIF_14_FONT_ID, contentTop + contentHeight / 2, tr(STR_PHONE_PUSH_LOADING));
  } else if (state == State::ERROR) {
    renderer.drawCenteredText(NOTOSERIF_14_FONT_ID, contentTop + contentHeight / 2, errorMessage.c_str());
  } else if (state == State::EMPTY) {
    renderer.drawCenteredText(NOTOSERIF_14_FONT_ID, contentTop + contentHeight / 2, tr(STR_PHONE_PUSH_EMPTY));
  } else {
    const int itemCount = static_cast<int>(cloudItems.size());
    drawCloudList(listRect, itemCount, selectedIndex);
  }

  // ── 4. 底部按钮提示 ────────────────────────────────────────────────────────
  // [2026-10-09 失败态"重试"] 可重试的 ERROR 态把确认键提示换成 tr(STR_RETRY)(中"重试"/英"Retry"/日"再試行"),
  //   与 loop() 里 state==ERROR && canRetry_ 的 Confirm 分支成对出现——显示与响应必须同源, 否则会出现
  //   "提示有重试但按了没反应"或"没提示却能重试"。
  // [2026-11-06 屏蔽] Open 提示隐藏(确认键打开功能暂时关闭, 用户指令): 确认键位置不再显示 "Open"。
  //   ERROR 态的 "Retry" 提示与重试功能无关于打开, 保留。恢复 Open 时改回:
  //   : (isSelectedOpenable() ? tr(STR_OPEN) : "")
  const char* openLabel = (state == State::ERROR && canRetry_)
                              ? tr(STR_RETRY)
                              : "";
  // [2026-10-28] 左右键提示: 与 loop() 映射一致 —— Button::Left=上一项(NavPrevious)、Button::Right=下一项(NavNext)
  //   (见 loop() :1035-1054: Up/Left 同为上一项、Down/Right 同为下一项)。此前 btn3/btn4 传空串, 用户看不到左右键用途。
  //   沿用全工程列表类界面惯例(RecentBooksPicker/FileBrowser/Settings 等)填 tr(STR_DIR_LEFT)/tr(STR_DIR_RIGHT)。
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), openLabel, tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

// 【作用】判断当前选中项是否"可打开"——用于决定底部是否显示 Open 按钮提示。
//         [2026-11-06] 调用点已随"确认键打开功能屏蔽"一起停用(render 不再显示 Open 提示),
//         本函数保留供恢复时直接改回(见 render 的 openLabel 注释)。
//         条件：处于 LIST 状态、selectedIndex 合法（项是已下载 status==1）。
//         注：[2026-09-12 需求] 短按 Confirm 改为"按文件格式打开"任意已下载项(书籍→阅读器,
//         图片→图片查看器, bmp→BmpViewer), 故不再限定 type==FILE_TYPE_BOOK; 类型分派交给
//         ActivityManager::goToReader 按扩展名完成(见 ReaderActivity::onEnter 的 isImageFile/isBmpFile 分支)。
//         这里【不】检查文件是否存在(每帧渲染都查 SD 会拖慢刷新)；文件缺失在真正按下 Open 时由 handleSelection 检查。
// 【入参】无（读 state / selectedIndex / cloudItems）。
// 【返回值】bool — true=显示 Open 提示且按 Confirm 会尝试打开；false=不显示、按下无效果。
bool PhonePushActivity::isSelectedOpenable() const {
  if (state != State::LIST) return false;
  if (selectedIndex < 0 || selectedIndex >= static_cast<int>(cloudItems.size())) return false;
  return true;  // 任意已下载项均可按格式打开
}

// 【作用】根据业务类型返回列表图标位图。
// 【入参】item — 要判断的云文件项。
// 【返回值】const uint8_t* — FILE_TYPE_BOOK(0) 用 txt64 位图；其它类型用 png64 位图。
//         两个位图均由 PNG（images/txt64.png / images/png64.png）预格式化为 36×36、1-bit、
//         MSB-first、bit0=墨（黑）的渲染器可读格式（见 src/components/icons/txt64_icon.h / png64_icon.h）。
const uint8_t* PhonePushActivity::iconForItem(const CloudFileItem& item) const {
  // 图标按云端返回的【业务类型】选择（而非文件名扩展名）：
  //   FILE_TYPE_BOOK(0)       -> 书籍/文本类，用 images/txt64.png 转换得到的位图；
  //   其它(壁纸1/书封2/屏保3) -> 图片类，用 images/png64.png 转换得到的位图。
  if (item.type == FILE_TYPE_BOOK) {
    return Txt64IconBitmap;
  }
  return Png64IconBitmap;
}

// [2026-08-27] coverForItem 已移除: 云端列表项左侧统一用 iconForItem 业务类型图标(见 drawCloudList),
//   不再从 /cloud/<type_id>/cover.png 解码封面, 故封面缓存(coverCache_)与解码逻辑一并删除。

// 【作用】计算云端列表的【行步距】= 相邻两项顶部间距 = 线框高度 + kCloudItemGap(8)。详见头文件声明。
//        核心: 文件名的行高必须按"当前语言实际会用的字体"取 —— 中文/日文下会 fallback 到 >=14pt 的
//        SD CJK 字体, 行高比拉丁 10pt 大不少; 若按固定常量估高度就会算矮, 文字被画到线框【外面】。
//        [2026-09-17 需求] 项内容已简化为"图标 + 文件名"(移除类型名与 path 行), 故线框只需容纳
//        max(图标高, 文件名行高) + 上下内边距, 内容在线框内居中。
// 【入参】无(读 cloudItems 与 renderer 的字体度量)。【返回值】行步距(px)。
int PhonePushActivity::cloudListRowStride() {
  // 取【全部条目】的行高上界(而非只算当前页): 保证同一帧里 loop()/drawPageContent()/drawCloudList()
  //   三处调用的返回值完全一致 → 分页指示与触摸换算不会跟实际绘制错位。
  int maxTitleH = 0;  // 文件名行(UI_10; 含 CJK 时 fallback 到 SD CJK 字体)的最大行高
  for (const auto& item : cloudItems) {
    // 作用: renderer.resolveTextFontId(fontId, text, style) -> int —— 按文本内容解析出"实际用于绘制的
    //   字体 ID": 文本含 CJK 且该字号登记了 SD 回退字体时返回回退字体 ID, 否则原样返回 fontId。
    // 作用: renderer.getLineHeight(fontId) -> int —— 该字体的行高(升部+降部, 单位 px)。
    maxTitleH = std::max(maxTitleH, renderer.getLineHeight(
        renderer.resolveTextFontId(UI_12_FONT_ID, item.name.c_str(), EpdFontFamily::REGULAR)));
  }
  // 字体度量取不到(SD 字体未就绪 / 列表为空) → 退回兜底固定步距, 行为与改动前一致。
  if (maxTitleH <= 0) return kCloudRowHeight;

  // 内容高度 = max(图标高, 文件名行高): 二者在线框内垂直居中, 线框需容纳较高者(通常为 36px 图标)。
  const int contentH = std::max(kCloudIconSize, maxTitleH);
  // 步距 = 内容高 + 顶部内边距 + 底部内边距 + 项间隙 → 线框高 = 步距 - 项间隙, 上下留白使内容居中。
  //   注: 不再把结果钳到 kCloudRowHeight(110) —— 移除两行文字后线框本就应收窄以贴合"图标 + 文件名"。
  return contentH + kCloudListTopPad + kCloudListBottomPad + kCloudItemGap;
}

// 【作用】自定义绘制云端列表（替代 GUI.drawList）：每项在线框内画【图标 + 文件名】，二者
//         【左对齐 + 垂直居中】；文件名最多 1 行，超长省略截断。
//         [2026-09-17 需求 v1] 已移除"类型名(typeName)"与"SD 卡路径(path:...)"两行, 每项只保留 图标 + 文件名 + 线框。
//         [2026-09-17 需求 v2] 布局改为"垂直居中, 不要水平居中": 图标 + 文件名从线框【左内沿】起排(左对齐),
//                 不再整体水平居中; 垂直方向仍以线框高为基准居中。
//         行步距用 cloudListRowStride()（按语言自适应），选中项画圆角高亮框、未选中项画灰线框。
//         仅作用于本界面，不影响其它共享 drawList 的列表。
// 【入参】rect — 列表区域；itemCount — 总项数；selectedIndex — 当前高亮项（含滚动分页）。
// 【返回值】无。
void PhonePushActivity::drawCloudList(const Rect& rect, int itemCount, int selectedIndex) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  // 本列表采用"自适应步距 + 带间隙 item 高度"布局：
  //   - rowStride 由 cloudListRowStride() 按当前语言【实际渲染字体】的行高算出 —— 中文/日文下
  //     文件名会 fallback 到 >=14pt 的 SD CJK 字体, 行高比拉丁 10pt 大不少, 所以步距会自动变大。
  //   - 线框高度 itemHeight = rowStride - kCloudItemGap(8), 在相邻两项之间留 8px 可见间隙(margin)。
  //   - pageItems 按同一个 rowStride 计算, 保证"每页项数 == 触摸换算 == 绘制"三者一致。
  //   - [2026-09-17 需求] 项内容 = 图标 + 文件名(已移除类型名 / path 两行), 二者在线框内:
  //     水平 = 【左对齐】(恒从线框左内沿 frameX + hPadding 起排, 不做居中); 垂直 = itemY + (itemHeight - 元素高)/2。
  const int rowStride = cloudListRowStride();
  const int itemHeight = rowStride - kCloudItemGap;
  const int pageItems = std::max(kMinPageItems, rect.height / rowStride);
  const int contentWidth = rect.width;
  constexpr int hPadding = 22;  // 水平内边距：在原有 12 基础上 +10（需求：item 内边距再增加 10）。
  // [2026-09-17] 图标边长与"行内顶部内边距 vPad"已不再需要: 项内容只剩 图标 + 文件名 且垂直居中,
  //   图标边长改用文件级常量 kCloudIconSize(见文件顶部, 与位图真实边长同源)。
  constexpr int cornerRadius = 6;  // 与 LyraTheme cornerRadius 对齐

  // item 圈选框（每个可见项都画）：
  //   选中项   -> 实线黑色圆角框(drawRoundedRect, 1px 黑)，最醒目；
  //   未选中项 -> 1px【灰线】框(drawGrayFrame，棋盘抖动≈50% 灰)，需求要求"没有选中的 item 用灰线框圈中"。
  // 线框内缩量随 item 内边距同步 +10(hPadding 12→22), 使高亮框与内容的间距与改前一致(gap=原 12px)。
  constexpr int frameInset = 10;  // 与 hPadding 的 +10 增量对齐
  const int frameX = rect.x + metrics.contentSidePadding + frameInset;
  const int frameW = contentWidth - metrics.contentSidePadding * 2 - frameInset * 2;

  // [2026-09-17 v2] 行内起始 x 统一叫 groupX, 但取值恒为线框左内沿 innerX(左对齐); 不再做水平居中计算。
  // [2026-11-14] 显示页首项来自 Activity 视口(滑动翻页不动选中项); 未滑动时
  //   listPageStart() 仍返回 selectedIndex/pageItems*pageItems, 行为与旧版一致。
  const int pageStart = listPageStart(selectedIndex, pageItems);
  for (int i = pageStart; i < itemCount && i < pageStart + pageItems; ++i) {
    const int itemY = rect.y + (i % pageItems) * rowStride;

    // 先画本行的圈选框，再画图标/文字，避免框线覆盖内容。
    // 框高用 itemHeight = rowStride - kCloudItemGap(8), 比步距少 8px, 在相邻 item 之间留出 8px 间隙。
    if (i == selectedIndex) {
      // 作用: drawRoundedRect(x, y, w, h, lineWidth, cornerRadius, state) -> 画圆角矩形描边；
      //       state=true 表示落黑墨（1px 实线黑框 = 当前选中项）。
      renderer.drawRoundedRect(frameX, itemY, frameW, itemHeight, 1, cornerRadius, true);
    } else {
      // 作用: drawGrayFrame(renderer, x, y, w, h) -> 用棋盘抖动画 1px 灰线矩形框（未选中项）。
      //       故意用直角矩形而非圆角：抖动图案在圆角弧线上会出现断点，直角边更整齐、灰度更均匀。
      drawGrayFrame(renderer, frameX, itemY, frameW, itemHeight);
    }

    // [2026-09-17 需求 v1] 项内容简化为"图标 + 文件名":
    //   已移除原"类型名(typeName)"行与"SD 路径(path:...)"行, 二者不再绘制。
    // [2026-09-17 需求 v2] 布局改为"垂直居中, 不要水平居中":
    //   图标 + 文件名从线框【左内沿】起排(左对齐), 不再整体水平居中;
    //   垂直方向仍以线框高 itemHeight 为基准居中(图标与文件名各自居中, 视觉齐平)。
    // 作用: iconForItem(cloudItems[i]) -> const uint8_t* 取该条目(按 item.type)对应的业务类型图标位图。
    const uint8_t* bmp = iconForItem(cloudItems[i]);

    // 文件名行高(按实际渲染字体; 含 CJK 时走 SD 回退字体, 行高更大)。垂直居中时作为"元素高"参与计算。
    const int titleLineH = renderer.getLineHeight(
        renderer.resolveTextFontId(UI_12_FONT_ID, cloudItems[i].name.c_str(), EpdFontFamily::REGULAR));

    // 线框内可用宽度(左右各留 hPadding); 文件名最多占"内宽 - 图标 - 图标/文字间距"。
    //   nameMaxW <= 0(极窄线框)时 truncatedText 返回空串 → 本行只画图标, 不会越界。
    const int innerX = frameX + hPadding;
    const int innerW = frameW - hPadding * 2;
    const int nameMaxW = std::max(0, innerW - kCloudIconSize - hPadding);

    // 作用: renderer.truncatedText(fontId, text, maxWidth, style) -> std::string
    //       超宽时以省略号(U+2026)做 UTF-8 安全截断到 <= maxWidth(内部用 getTextWidth 度量, 含 CJK 回退)。
    const std::string shownName =
        renderer.truncatedText(UI_12_FONT_ID, cloudItems[i].name.c_str(), nameMaxW, EpdFontFamily::REGULAR);

    // [v2] 左对齐: 行内起点恒为线框左内沿 innerX —— 不再测文本宽、不再算 groupW 与水平居中偏移。
    const int groupX = innerX;

    // 垂直居中: 图标与文件名都以线框高 itemHeight 为基准居中, 二者视觉齐平。
    const int iconY = itemY + (itemHeight - kCloudIconSize) / 2;
    // 作用: renderer.drawIcon(bitmap, x, y, size) -> 在 (x,y) 画 size×size 的 1bpp 单色图标。
    renderer.drawIcon(bmp, groupX, iconY, kCloudIconSize);

    const int textX = groupX + kCloudIconSize + hPadding;
    const int textY = itemY + (itemHeight - titleLineH) / 2;
    // 作用: drawLeftWrappedText(renderer, x, y, w, h, fontId, text, maxLines, black, style)
    //       在宽 w / 高 h 的框内【左对齐 + 垂直居中】绘制, 最多 maxLines 行;
    //       shownName 已按 nameMaxW 截断(恒 1 行), 故等价于在 (textX, textY) 画一行;
    //       w <= 0 / 空串时函数内部直接 return, 无需在此重复判空。
    drawLeftWrappedText(renderer, textX, textY, nameMaxW, titleLineH, UI_12_FONT_ID, shownName.c_str(), 1, true,
                        EpdFontFamily::REGULAR);
  }
}

// ===========================================================================
// 渲染
// ===========================================================================

// 【作用】在 RenderLock 保护下把整页画进 frameBuffer 并上屏。
//         版式（2026-08-24 改造）：标题栏 → 顶部云同步示意图(phonepush.png) → 英文状态文本+分页 →
//               文件列表（含滚动条/选中框） → 底部按钮提示。
// 【入参】RenderLock&& —— 渲染互斥锁，函数返回时自动释放。
// 【返回值】无。
void PhonePushActivity::render(RenderLock&&) {
  renderer.clearScreen();

  // [e39p1 低内存救急] 若 _prevFb 已释放, 本次渲染会经 displayBuffer 入口把它重建为全白基准,
  //   标记 prevFbReallocated_ 让 onExit 走 ensure+全清恢复路径(避免后续界面残影)。
  if (prevFbReleased_) prevFbReallocated_ = true;

  // 弹框激活: 在整页底图上叠加对话框, 用 HALF_REFRESH 半刷上屏(保留背景), 不能用 OptionPopup::processRender
  //   (其内部 displayBuffer() 默认 FULL_REFRESH 会走 e-ink GC 强波形抹掉底图)。与 SavedNetworksActivity 同范式。
  //   删除进行中(deleting_) 也走同款遮罩: 叠加"删除中..."对话框, 结果回来后 deleting_ 置 false 即移除。
  const bool popupActive = menuPopup_.isActive() || deleting_;

  // 画整页(标题栏 / 横幅 / 状态行 / 列表 / 底部提示)但不推屏, 供下方两种上屏路径复用。
  drawPageContent();

  if (popupActive) {
    // 只画 dialog(覆盖在列表之上), 不推屏; 由我们控制上屏以保留底层列表。
    if (menuPopup_.isActive()) menuPopup_.render(renderer);
    if (deleting_) GUI.drawPopup(renderer, tr(STR_DELETING), /*refresh=*/false);  // 不自行刷新, 由下方统一上屏
    // [2026-10-22 白刷 v2.1] 弹窗上屏原为 HALF_REFRESH: e39p1 上 Half 也映射 GC 波形
    //   (useGc = Full || Half, Uc8279Driver.cpp:487) 且本路径不预约白刷 → 菜单打开/导航/
    //   删除遮罩每次都是 LUT_GC 黑闪。改预约 forceSoftClearNext(): 白闪 ~600ms 过渡,
    //   终态 = 列表+弹窗合成帧不变。注意预约会把本次刷新升级为全清(_prevFb 清白 +
    //   FULL_REFRESH), 与 CloudBookDownloadActivity 的白刷行为一致。
    //   [2026-11-06 噪点排查·白→黑] 改回 forceFullClearNext()(GC 黑闪), 见 onExit 同名注释。
    //   [2026-11-10 黑基常开化] 黑基模式下改走 FAST_REFRESH 黑基差分帧(无闪): 差分台账恒黑,
    //     合成帧(列表+弹窗)一次全幅重写语义上屏。关键: HALF_REFRESH 不能用 —— facade 黑基分支
    //     原样透传 mode, 驱动侧 useGc = Full || Half → 仍选 LUT_GC 黑闪(白基路径的预约机制在
    //     黑基分支不存在, 预约 forceFullClearNext 也只是把帧转 GC, 同样黑闪)。
    if (display.isBlackBaseMode()) {
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    } else {
      renderer.forceFullClearNext();
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
    return;
  }

  // [2026-10-14 修复] e-ink 默认 FAST_REFRESH 走 DU 差分刷: 部分面板不刷白旧黑像素, 状态/错误文案切换瞬间
  //   同 Y 旧字残留叠加 = 用户反馈的"某些机器中间文字重叠"(如 LOADING "Loading cloud Wi-Fi…" 与
  //   ERROR "WiFi not connected…" 叠在一起)。内容签名(state + errorMessage)变化时走一次 GC 全清对齐面板,
  //   内容不变仍走 DU 不闪屏。范式见 CloudBookDownloadActivity.cpp:1092。
  // [2026-10-22 白刷] GC 黑闪预约改走 forceSoftClearNext(): 清残影/重饱和强度与 GC 相同,
  //   仅白区不再被拉黑 → 状态切换时整屏白闪过渡, 不再黑闪。不支持白侧波形的面板自动退化 GC。
  //   [2026-10-22 v2.1 生效] LUT_SOFT = LUT_GC 5 字节差(全组 row0 B1 砍 22 帧不驱 padding,
  //   极性位全厂商原值), soft 预约真实走白刷(整屏白闪 ~600ms), 见 Uc8279Driver.cpp 表注释。
  //   [2026-11-06 噪点排查·白→黑] 改回 forceFullClearNext()(GC 黑闪)。
  //   [2026-11-10 用户指令] 黑基模式(FLASH_SOFT_DU 常开)下取消该预约 —— 这就是"加载云端列表
  //   跳到请绑定设备提示黑闪一下"的根因(设备未绑定时 state 变化触发)。黑基差分帧(LUT_DU_BLACKBASE)
  //   台账恒黑: 新帧每个白像素被 BW 组驱白(覆盖一切旧字残留)、每个黑像素 BB 组黑驱 14 帧,
  //   "文字重叠"问题在黑基差分下天然不存在, 无需 GC 全清(885ms 黑闪)。
  if (state != lastRenderedState_ || errorMessage != lastRenderedErr_) {
    if (!display.isBlackBaseMode()) {
      renderer.forceFullClearNext();
    }
    lastRenderedState_ = state;
    lastRenderedErr_ = errorMessage;
  }

  renderer.displayBuffer();
}
