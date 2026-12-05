#include "LyraTheme.h"

#include <GfxRenderer.h>
#include <Logging.h>  // [列表卡顿插桩 2026-10-21] LOG_DBG —— drawList 子段耗时日志
#include <WiFi.h>  // issue #4: WiFi.status()/localIP() 查询 Wi-Fi 开关与信号，状态栏画 Wi-Fi 图标
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <I18n.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "RecentBooksStore.h"
#include "components/UITheme.h"
#include "CrossPointSettings.h"  // SETTINGS.showButtonLabels —— "Show Button Labels"开关, 闸控按键提示条绘制
#include "util/CoverImage.h"  // CoverImage::decodeTo1bppFromFile(PNG/JPG 封面回退直写)
#include "components/icons/book.h"
#include "components/icons/book24.h"
#include "components/icons/bookmark.h"
#include "components/icons/clouddownload.h"
#include "components/icons/cover.h"
#include "components/icons/file24.h"
#include "components/icons/folder.h"
#include "components/icons/folder24.h"
#include "components/icons/home96.h"
#include "components/icons/hotspot.h"
#include "components/icons/image24.h"
#include "components/icons/library.h"
#include "components/icons/qrcode.h"
#include "components/icons/recent.h"
#include "components/icons/settings2.h"
#include "components/icons/text24.h"
#include "components/icons/transfer.h"
#include "components/icons/update.h"
#include "components/icons/wifi.h"
#include "fontIds.h"
#include "images/Logo100.h"

// Internal constants
namespace {
constexpr int hPaddingInSelection = 8;
// [2026-09-12] 首页标题栏底部分隔线相对"标题栏底边"的偏移量(像素)。
//   其它页面的分隔线用固定偏移 3(线在 rect.y + rect.height - 3 处);
//   首页([2026-09-12] 起 title 传 nullptr, 已不画产品名文字)仍要这条线, 且需整体上移:
//   原位置 ≈58 会紧贴下方图书封面可见边框(顶边 ≈ homeTopPadding + 8 = 64, 仅剩 ~4px)。
//   这里取 11(= 3 + 8)把线上移到 y≈50, 与封面边框留出约 12px 间隙, 视觉上不再"贴住"封面。
//   调大 = 线更高(离封面更远); 调小 = 线更低。
constexpr int kHomeHeaderDividerOffset = 11;
// 【2026-08-22 圆角加大 6→12】用户要求首页功能按钮和其它所有圆角矩形"再圆一点";
//       原 6 是早期与 SSD1680 1px/3px 边框搭配的值, 在大色块的网格选中文案下偏尖锐。
//       drawRoundedRect 的 lineWidth 会被 min(lineWidth, cornerRadius) 夹住, 所以 1px/3px 边框
//       不会因为 cornerRadius=12 而被圆角"咬掉"变成虚线 / 缺角。
//   影响: drawButtonMenu(首页 3x2 网格) / drawList 选中线框 / drawTabBar 标签胶囊
//         / drawPopup 圆角矩形 / drawButtonHints 等共享圆角的所有调用;
//         唯一被"反向影响"的是 ButtonHint 的外框 —— 但本批次又把 ButtonHint 边框删掉了,
//         所以最终在屏上看不到任何因圆角变大带来的副作用。
constexpr int cornerRadius = 12;
// —————— 列表字号策略 2026-08-22 ——————
// drawList 是全工程(13 个 drawList 调用点)共享入口, 但用户只希望 Settings 列表文字
// 看起来比一般列表大一档。我们用一个"行高阈值"走局部字号切换:
//   - 普通列表 rowH ≤ 56        → 仍用 UI_12_FONT_ID(默认)
//   - Settings 等"加大"行 rowH≥60 → 升档到 NOTOSANS_14_FONT_ID(粗看正好两号字)
// 阈值 60/56 之间留 4 像素死区, 防止某些 rowHeightOverride=58 的轻微调整触发档位跳变。
//   maxListValueWidth(值列宽上限)随档位同步放大, 避免 14pt 字挤压把值截成 "..."。
//   dimmed 抖动、outline 选中线粗细等不随字号档变化。
constexpr int kSettingsRowFontThreshold = 60;
constexpr int kSettingsRowValueWidth = 240;
constexpr int topHintButtonY = 345;
constexpr int maxListValueWidth = 200;
constexpr int mainMenuIconSize = 32;
constexpr int listIconSize = 24;
// 【2026-08-22 首页封面加宽 +30】用户要求首页"继续阅读"卡片的图书封面宽度增加 30px。
//   封面矩形宽度 coverWidth 有两个来源:
//     ① 无封面(占位 Logo): homeCoverHeight * 0.6 = 135  → 加宽后 165
//     ② 有封面 BMP:        bitmap.getWidth()            → 加宽后 imgW + 30
//   注意 GfxRenderer::drawBitmap 只在 fitScale < 1 时等比缩小、绝不放大(GfxRenderer.cpp:1291),
//   所以"把 maxWidth 传大 30"并不会把封面图拉宽; 真正变宽的是封面矩形(边框)本身,
//   位图仍按原尺寸 1:1 绘制并在加宽后的矩形内水平居中(左右各留 15px), 避免非等比拉伸变形。
constexpr int kCoverExtraWidth = 30;
int coverWidth = 0;

const uint8_t* iconForName(UIIcon icon, int size) {
  if (size == 24) {
    switch (icon) {
      case UIIcon::Folder:
        return Folder24Icon;
      case UIIcon::Text:
        return Text24Icon;
      case UIIcon::Image:
        return Image24Icon;
      case UIIcon::Book:
        return Book24Icon;
      case UIIcon::File:
        return File24Icon;
      default:
        return nullptr;
    }
  } else if (size == 32) {
    switch (icon) {
      case UIIcon::Folder:
        return FolderIcon;
      case UIIcon::Book:
        return BookIcon;
      case UIIcon::Recent:
        return RecentIcon;
      case UIIcon::Settings:
        return Settings2Icon;
      case UIIcon::Transfer:
        return TransferIcon;
      case UIIcon::Library:
        return LibraryIcon;
      case UIIcon::Wifi:
        return WifiIcon;
      case UIIcon::Hotspot:
        return HotspotIcon;
      case UIIcon::Bookmark:
        return BookmarkIcon;
      case UIIcon::QrCode:
        return QrCodeIcon;
      case UIIcon::CloudDownload:
        return CloudDownloadIcon;
      case UIIcon::UpdateApp:
        return UpdateIcon;
      default:
        return nullptr;
    }
  } else if (size == 96) {
    // [2026-09-16 v2 锯齿优化] 首页菜单原生 96x96 抗锯齿位图: 离线 8x 超采样 + BOX 均值
    // 缩小 + 50% 阈值二值化生成(components/icons/home96.h, 脚本 gen_home_icons_96.py),
    // 存储格式与旧 32px 位图完全一致, 由 drawButtonMenu 以 scale=1 直接绘制 —— 边缘是
    // 干净 1px 台阶, 无散点。v1 曾用 Floyd-Steinberg 抖动, 会把边缘灰阶扩散成两侧散点,
    // 反白(选中格白图标)时视觉上就是"很深的毛边锯齿", v2 弃用抖动改纯阈值。
    // 书籍图标 v2 换设计: 合上书(圆角封面+书脊+标题行), 以直线/大圆角为主, 1bpp 下台阶最少。
    // 仅首页大格子使用; 其他界面仍走 24/32px 位图分支, 不受影响。
    switch (icon) {
      case UIIcon::Book:
        return BookIcon96;
      case UIIcon::Folder:
        return FolderIcon96;
      case UIIcon::Settings:
        return SettingsIcon96;
      case UIIcon::Transfer:
        return TransferIcon96;
      default:
        return nullptr;  // 无 96 位图的图标 -> 调用方回退 32px 放大路径
    }
  }
  return nullptr;
}

// 作用: 取图标位图并回报其【原生边长】outNativeSize(24/32/96), 供调用方决定是否需要缩放绘制。
//   为什么需要: iconForName 的 32px 分支只覆盖 Folder/Book/菜单图标, 缺 Text/Image/File
//   (这三者只有 24px 资产)。列表若按 32px 取图会拿到 nullptr -> 整行没有图标
//   (2026-09-27 用户报: jpg/txt/png 无图标)。此处做回退: 请求尺寸无资产时退回 24px,
//   并如实回报原生边长, 由调用方用 drawIconScaledTo 最近邻放大到目标尺寸。
// 入参: icon = 图标枚举; requestedSize = 期望屏上边长(如 32);
//       outNativeSize = [输出]返回位图的真实边长; 无任何可用资产时置 0。
// 返回值: 位图指针; 无可用资产时返回 nullptr。
const uint8_t* iconForNameSized(UIIcon icon, int requestedSize, int& outNativeSize) {
  const uint8_t* bmp = iconForName(icon, requestedSize);
  if (bmp != nullptr) {
    outNativeSize = requestedSize;
    return bmp;
  }
  const uint8_t* small = iconForName(icon, 24);
  if (small != nullptr) {
    outNativeSize = 24;
    return small;
  }
  outNativeSize = 0;
  return nullptr;
}

// ---------------------------------------------------------------------------
// [首页网格视觉 2026-08-05] 3x2 功能网格的排版常量
//
// 背景(改前的三个问题):
//   1) 未选中格子用 1px 的 Color::LightGray 抖动环做线框 —— 在 1-bit 墨水屏上
//      LightGray 只有约 31% 的黑点, 1px 宽的环相当于"虚线", 几乎看不见;
//   2) 线框正好画在单元格矩形上, 相邻格子之间只剩 homeMenuGridGap(16px), 而
//      文字又是单行不换行、宽度经常超过单元格(如 "Return to Reading" 在 162px
//      宽的格子里要占 ~200px), 溢出的文字直接填满 gap, 视觉上就是"没有 padding";
//   3) 图标固定 32px, 但 3 列布局下单元格约 162x183, 32px 图标显得很小。
//
// 修法: 线框在单元格内再内缩 kHomeCellInset(可见间距 = gap + 2*inset = 24px),
//       线框改纯黑实线, 图标按整数倍放大, 文字换行并留左右内边距。
// ---------------------------------------------------------------------------

// 线框相对单元格的内缩量(px): 触摸命中仍按完整单元格算(homeMenuCellAtPoint 不变),
// 所以点击热区不会因为内缩而变小, 只是画面上多出一圈留白。
constexpr int kHomeCellInset = 4;
// 文字块相对线框的左右内边距(px): 保证换行后的文字不贴边、不压到圆角上。
constexpr int kHomeCellTextPad = 8;
// 图标放大倍数: 源位图 32px -> 屏上 96px。整数倍最近邻放大, 1bpp 图标不会糊。
// [2026-09-04 临时改动 2x2] 2 -> 3: 格子从 3 列的 ~162 见方变成 2x2 的 252x161(更宽),
//   64px 图标在大格子里显得太小, 放大到 96px 填充更饱满。
//   余量核算(e39p1, 格高 161): 线框内高 = 161 - 2*4 = 153; 图标 96 + 间距 6 + 单行标签 ~18
//   = 120 <= 153, 即使标签折成两行(36)也只有 138, 仍不越界。恢复 3x2 时改回 2。
constexpr int kHomeCellIconScale = 3;
// [2026-09-16 v2 锯齿优化] 首页图标原生位图边长: 96x96 抗锯齿位图(离线 8x 超采样 +
// BOX 均值缩小 + 50% 阈值二值化生成, 见 components/icons/home96.h 与 workspace 脚本
// gen_home_icons_96.py), 绘制 scale=1 —— 屏上边长与旧 32x3 路径相同(96), 但边缘
// 是干净 1px 台阶、无抖动散点, 不再有最近邻放大的 3x3 色块台阶。无 96 位图的图标自动回退旧路径。
constexpr int kNativeHomeIconSize = 96;
// 标签最多显示几行, 超出由 wrappedText 用省略号(U+2026)截断。
constexpr int kHomeCellMaxTextLines = 2;
// 未选中/选中的线框粗细(px): 都是纯黑实线, 靠粗细区分, 保证两种状态都清晰可见。
constexpr int kHomeCellFrameNormal = 1;
constexpr int kHomeCellFrameSelected = 3;

// 作用: 把 1bpp 方形图标按整数倍最近邻放大后绘制。
//       GfxRenderer::drawIcon 的 size 必须等于位图真实边长(它按 size 算 rowBytes),
//       所以无法直接传 64 去放大; 这里复刻 drawIcon 的方向映射再逐像素铺块。
// 入参: renderer  = 绘制目标(drawPixel 为 const, 故传 const 引用即可);
//       bitmap    = 1bpp 图标数据, MSB-first, 位为 0 表示有墨(与 drawIcon 一致);
//       x, y      = 放大后图标左上角的屏幕坐标;
//       size      = 源位图边长(本工程主菜单图标为 32);
//       scale     = 放大倍数(>=1), 屏上实际边长 = size * scale;
//       ink       = 是否画黑墨(true=墨/false=反白/留白)。首页选中态要"白图标浮在黑底上",
//                   故对选中格传 ink=false(调用方决定)。默认 true 保持旧调用行为不变。
// 返回值: 无。
void drawIconScaled(const GfxRenderer& renderer, const uint8_t bitmap[], const int x, const int y, const int size,
                    const int scale, const bool ink = true) {
  if (bitmap == nullptr || size <= 0 || scale <= 0) return;
  const int rowBytes = (size + 7) / 8;
  for (int row = 0; row < size; row++) {
    for (int col = 0; col < size; col++) {
      const uint8_t byte = bitmap[row * rowBytes + (col >> 3)];
      const bool pixelInk = ((byte >> (7 - (col & 7))) & 1) == 0;  // 位 0 = 有墨
      if (!pixelInk) continue;
      // 方向映射与 GfxRenderer::drawIcon 完全一致: 源(row,col) -> 屏(size-1-row, col),
      // 主题都在强制 Portrait 下渲染, 沿用同一套映射图标朝向才不会转 90 度。
      const int bx = x + (size - 1 - row) * scale;
      const int by = y + col * scale;
      for (int dy = 0; dy < scale; dy++) {
        for (int dx = 0; dx < scale; dx++) {
          renderer.drawPixel(bx + dx, by + dy, ink);  // 选中态 grid 填黑底, 图标绘反白(ink=false)
        }
      }
    }
  }
}

// 作用: 把 1bpp 方形图标从 srcSize 最近邻缩放到 dstSize 绘制（支持缩小；drawIconScaled 只能整数放大）。
//       GfxRenderer::drawIcon 的 size 必须等于位图真实边长, 无法直接传缩放值, 故这里逐像素映射。
// 入参: renderer = 绘制目标; bitmap = 1bpp 图标(MSB-first, 位 0=有墨);
//       x, y = 缩放后图标左上角屏幕坐标; srcSize = 源位图边长(如 32); dstSize = 屏上边长(如 16)。
// 返回值: 无。
void drawIconScaledTo(const GfxRenderer& renderer, const uint8_t* bitmap, const int x, const int y,
                      const int srcSize, const int dstSize) {
  if (bitmap == nullptr || srcSize <= 0 || dstSize <= 0) return;
  const int srcRowBytes = (srcSize + 7) / 8;
  for (int row = 0; row < srcSize; row++) {
    for (int col = 0; col < srcSize; col++) {
      const uint8_t byte = bitmap[row * srcRowBytes + (col >> 3)];
      const bool ink = ((byte >> (7 - (col & 7))) & 1) == 0;  // 位 0 = 有墨
      if (!ink) continue;
      // 方向映射与 GfxRenderer::drawIcon / drawIconScaled 完全一致: 源(row,col) -> 屏(srcSize-1-row, col)。
      const int dx = x + (srcSize - 1 - row) * dstSize / srcSize;
      const int dy = y + col * dstSize / srcSize;
      renderer.drawPixel(dx, dy, true);
    }
  }
}
}  // namespace

void LyraTheme::fillBatteryIcon(const GfxRenderer& renderer, Rect rect, uint16_t percentage) const {
  const bool charging = powerManager.isBatteryCharging();

  if (charging) {
    // 充电中: 复用当前 UI — 整块填充 + 闪电图标
    const int bodyW = rect.width - 5;  // 与三块式 bodyW 一致, 充电时整块填满
    renderer.fillRect(rect.x + 2, rect.y + 2, bodyW, rect.height - 4);
    // 闪电图标水平居中: drawBatteryLightningBolt 的像素列范围约 boltX+1..boltX+5,
    // 视觉中心在 boltX+3; 电池主体区间 [rect.x+2, rect.x+2+bodyW-1],
    // 中心 = rect.x+2+(bodyW-1)/2 → boltX = rect.x+2+(bodyW-1)/2-3。
    // 用算式而非写死, 这样无论 batteryWidth 改多大闪电都居中。
    const int boltX = rect.x + 2 + (bodyW - 1) / 2 - 3;
    drawBatteryLightningBolt(renderer, boltX, rect.y + 2);
    return;
  }

  // [2026-11-16 四格式电量显示(用户要求, 原 2026-08-04 三块式 + pct 40/80 边界废除)]:
  //   <3.6V    → 亮起 1 格
  //   3.6-3.8V → 亮起 2 格
  //   3.8-4.0V → 亮起 3 格
  //   >=4.0V   → 亮起 4 格(满格)
  //   判定直接读电池电压(powerManager.getBatteryMillivolts())而非 percentage —— 与
  //   BatteryMonitor 标定表解耦, 标定改动不影响档位; main.cpp 的 bucket 去抖档位
  //   (3600/3800/4000mV + 20mV 死区)与本处边界一致。percentage 形参保留仅为签名兼容。
  // 作用: HalPowerManager::getBatteryMillivolts() -> uint16_t —— 单次读电池电压(mV),
  //       内部 BatteryMonitor::readMillivolts() 按板型自动选 I2C 电量计/M5 PM1/ADC 分压路径。
  (void)percentage;
  const uint16_t mv = powerManager.getBatteryMillivolts();
  const int bodyX = rect.x + 2;
  const int bodyY = rect.y + 2;
  const int bodyW = rect.width - 5;   // 预留右侧充电端子凸起
  const int bodyH = rect.height - 4;
  if (bodyW <= 0 || bodyH <= 0) return;

  const int gap = 1;
  const int blockW = (bodyW - 3 * gap) / 4;  // 四等分块宽(格间留 1px 间隙)
  const int blocks = (mv < 3600) ? 1 : (mv < 3800) ? 2 : (mv < 4000) ? 3 : 4;
  for (int i = 0; i < blocks; ++i) {
    renderer.fillRect(bodyX + i * (blockW + gap), bodyY, blockW, bodyH);
  }
}

void LyraTheme::drawHeader(const GfxRenderer& renderer, Rect rect, const char* title, const char* subtitle,
                           bool titleVerticallyCentered) const {
  renderer.fillRect(rect.x, rect.y, rect.width, rect.height, false);

  const bool showBatteryPercentage =
      SETTINGS.hideBatteryPercentage != CrossPointSettings::HIDE_BATTERY_PERCENTAGE::HIDE_ALWAYS;
  // Position icon at right edge, drawBatteryRight will place text to the left
  // batteryRightMargin = 图标右边缘距屏幕右边距(像素)。默认 12; 用户要求整体往左靠 80 → 12+80=92。
  // 想继续左右微调, 改这个值即可(数值越大图标越靠左)。
  // 右侧集群仅电池(已按用户需求 2026-08-13 移除顶栏左上角 Wi-Fi 图标)。
  const int rightClusterWidth = LyraMetrics::values.batteryWidth;
  constexpr int kRightEdgePad = 26;  // 电池距屏幕右边缘内边距(原 6 + 用户追加 20)
  const int batteryX = rect.x + rect.width - rightClusterWidth - kRightEdgePad;
  drawBatteryRight(renderer,
                   Rect{batteryX, rect.y + 5, LyraMetrics::values.batteryWidth, LyraMetrics::values.batteryHeight},
                   showBatteryPercentage);

  // [2026-08-19] activity 标题字号 UI_12→NOTOSANS_14
  int maxTitleWidth = title != nullptr ? renderer.getTextWidth(NOTOSANS_14_FONT_ID, title, EpdFontFamily::BOLD) : 0;
  int maxSubtitleWidth =
      subtitle != nullptr ? renderer.getTextWidth(UI_12_FONT_ID, subtitle, EpdFontFamily::REGULAR) : 0;

  // Available space is the distance between the side paddings, and a with side padding between title and subtitle.
  const int availableSpace = rect.width - LyraMetrics::values.contentSidePadding * 3;

  if (maxTitleWidth + maxSubtitleWidth > availableSpace) {
    if ((maxTitleWidth > availableSpace / 2) && (maxSubtitleWidth > availableSpace / 2)) {
      // Both are wider then half the space, truncate both.
      maxTitleWidth = availableSpace / 2;
      maxSubtitleWidth = availableSpace / 2;
    } else {
      // Truncate the the longest one
      if (maxTitleWidth > maxSubtitleWidth) {
        maxTitleWidth = availableSpace - maxSubtitleWidth;
      } else {
        maxSubtitleWidth = availableSpace - maxTitleWidth;
      }
    }
  }

  if (title) {
    // 标题垂直位置:
    //   标准标题栏(其它页面): 沿用原固定偏移 batteryBarHeight + 3, 标题落在标题栏下部。
    //   首页标题栏(titleVerticallyCentered=true): 标题在标题栏内【垂直居中】——
    //     可用高度 = rect.height - 3(扣掉底部 3px 分隔线所占的行),
    //     文字行高 = getLineHeight(14pt) = advanceY = 40(该字体 ascender=32 / descender=-9,
    //     用"整行盒"居中比只取 ascender 更贴近视觉中心), 上下留白相等:
    //         titleY = rect.y + (可用高度 - 行高) / 2
    //     实测(首页): rect.y=5, rect.height=56 → (56-3-40)/2 = 6 → titleY = 11,
    //     基线 = 11 + 32 = 43, 字面 22..43, 视觉中心 ≈32.5 ≈ 标题栏中心 (5+58)/2 = 31.5。
    int titleY;
    if (titleVerticallyCentered) {
      const int bandHeight = rect.height - 3;  // 扣掉底部 3px 分隔线
      const int lineHeight = renderer.getLineHeight(NOTOSANS_14_FONT_ID);
      titleY = rect.y + (bandHeight - lineHeight) / 2;
      // 宽度上限: 标题不得压到右侧电池图标(与其左边缘留 8px 间隙); 结果为正才生效。
      const int maxInlineTitleWidth = batteryX - LyraMetrics::values.contentSidePadding - 8;
      if (maxInlineTitleWidth > 0 && maxInlineTitleWidth < maxTitleWidth) {
        maxTitleWidth = maxInlineTitleWidth;
      }
    } else {
      titleY = rect.y + LyraMetrics::values.batteryBarHeight + 3;
    }
    auto truncatedTitle = renderer.truncatedText(NOTOSANS_14_FONT_ID, title, maxTitleWidth, EpdFontFamily::BOLD);
    renderer.drawText(NOTOSANS_14_FONT_ID, rect.x + LyraMetrics::values.contentSidePadding, titleY,
                      truncatedTitle.c_str(), true, EpdFontFamily::BOLD);
  }

  // 标题栏底部分隔线: [2026-09-12] 与 title 解耦 —— 首页去掉产品名后 title 传 nullptr, 但仍需这条线。
  //   · 其它页面: title != nullptr → 偏移恒为 3, 与改动前逐像素一致(线在 rect.y + rect.height - 3)。
  //   · 首页(全工程唯一传 titleVerticallyCentered=true 的调用方, 见 HomeActivity::render):
  //     用 kHomeHeaderDividerOffset 上移, 与下方封面可见边框拉开间隙(具体数值与原因见文件顶部常量注释)。
  if (title || titleVerticallyCentered) {
    const int dividerOffset = titleVerticallyCentered ? kHomeHeaderDividerOffset : 3;
    const int dividerY = rect.y + rect.height - dividerOffset;
    renderer.drawLine(rect.x, dividerY, rect.x + rect.width - 1, dividerY, 3, true);
  }

  if (subtitle) {
    auto truncatedSubtitle = renderer.truncatedText(UI_12_FONT_ID, subtitle, maxSubtitleWidth, EpdFontFamily::REGULAR);
    int truncatedSubtitleWidth = renderer.getTextWidth(UI_12_FONT_ID, truncatedSubtitle.c_str());
    renderer.drawText(UI_12_FONT_ID,
                      rect.x + rect.width - LyraMetrics::values.contentSidePadding - truncatedSubtitleWidth,
                      rect.y + 50, truncatedSubtitle.c_str(), true);
  }
}

void LyraTheme::drawSubHeader(const GfxRenderer& renderer, Rect rect, const char* label, const char* rightLabel) const {
  int currentX = rect.x + LyraMetrics::values.contentSidePadding;
  int rightSpace = LyraMetrics::values.contentSidePadding;
  if (rightLabel) {
    auto truncatedRightLabel =
        renderer.truncatedText(UI_12_FONT_ID, rightLabel, maxListValueWidth, EpdFontFamily::REGULAR);
    int rightLabelWidth = renderer.getTextWidth(UI_12_FONT_ID, truncatedRightLabel.c_str());
    renderer.drawText(UI_12_FONT_ID, rect.x + rect.width - LyraMetrics::values.contentSidePadding - rightLabelWidth,
                      rect.y + 7, truncatedRightLabel.c_str());
    rightSpace += rightLabelWidth + hPaddingInSelection;
  }

  auto truncatedLabel = renderer.truncatedText(
      UI_12_FONT_ID, label, rect.width - LyraMetrics::values.contentSidePadding - rightSpace, EpdFontFamily::REGULAR);
  renderer.drawText(UI_12_FONT_ID, currentX, rect.y + 6, truncatedLabel.c_str(), true, EpdFontFamily::REGULAR);

  renderer.drawLine(rect.x, rect.y + rect.height - 1, rect.x + rect.width - 1, rect.y + rect.height - 1, true);
}

void LyraTheme::drawTabBar(const GfxRenderer& renderer, Rect rect, const std::vector<TabInfo>& tabs,
                           bool selected) const {
  int currentX = rect.x + LyraMetrics::values.contentSidePadding;

  if (selected) {
    renderer.fillRectDither(rect.x, rect.y, rect.width, rect.height, Color::LightGray);
  }

  for (const auto& tab : tabs) {
    const int textWidth = renderer.getTextWidth(UI_12_FONT_ID, tab.label, EpdFontFamily::REGULAR);

    if (tab.selected) {
      if (selected) {
        renderer.fillRoundedRect(currentX, rect.y + 1, textWidth + 2 * hPaddingInSelection, rect.height - 4,
                                 cornerRadius, Color::Black);
      } else {
        renderer.fillRectDither(currentX, rect.y, textWidth + 2 * hPaddingInSelection, rect.height - 3,
                                Color::LightGray);
        renderer.drawLine(currentX, rect.y + rect.height - 3, currentX + textWidth + 2 * hPaddingInSelection,
                          rect.y + rect.height - 3, 2, true);
      }
    }

    renderer.drawText(UI_12_FONT_ID, currentX + hPaddingInSelection, rect.y + 6, tab.label, !(tab.selected && selected),
                      EpdFontFamily::REGULAR);

    currentX += textWidth + LyraMetrics::values.tabSpacing + 2 * hPaddingInSelection;
  }

  renderer.drawLine(rect.x, rect.y + rect.height - 1, rect.x + rect.width - 1, rect.y + rect.height - 1, true);
}

bool LyraTheme::tabIndexFromPoint(const GfxRenderer& renderer, const Rect rect, const std::vector<TabInfo>& tabs,
                                  const int x, const int y, int& index) const {
  if (tabs.empty() || y < rect.y || y >= rect.y + rect.height) {
    return false;
  }

  int currentX = rect.x + LyraMetrics::values.contentSidePadding;
  for (size_t i = 0; i < tabs.size(); i++) {
    const int textWidth = renderer.getTextWidth(UI_12_FONT_ID, tabs[i].label, EpdFontFamily::REGULAR);
    const int tabWidth = textWidth + 2 * hPaddingInSelection;
    const int left = (i == 0) ? rect.x : currentX - LyraMetrics::values.tabSpacing / 2;
    const int right = currentX + tabWidth + LyraMetrics::values.tabSpacing / 2;
    if (x >= left && x < right) {
      index = static_cast<int>(i);
      return true;
    }
    currentX += tabWidth + LyraMetrics::values.tabSpacing;
  }

  return false;
}

int LyraTheme::getListRowStep(bool hasSubtitle) const {
  int rowHeight = (hasSubtitle) ? LyraMetrics::values.listWithSubtitleRowHeight : LyraMetrics::values.listRowHeight;
  return rowHeight;
}

int LyraTheme::getListPageItems(int contentHeight, bool hasSubtitle) const {
  const int rowStep = getListRowStep(hasSubtitle);
  if (rowStep <= 0) return 1;
  return std::max(1, contentHeight / rowStep);
}

void LyraTheme::drawList(const GfxRenderer& renderer, Rect rect, int itemCount, int selectedIndex,
                         const std::function<std::string(int index)>& rowTitle,
                         const std::function<std::string(int index)>& rowSubtitle,
                         const std::function<UIIcon(int index)>& rowIcon,
                         const std::function<std::string(int index)>& rowValue, bool highlightValue,
                         const std::function<bool(int index)>& rowDimmed, int rowHeightOverride, int iconSizeOverride,
                         int selectionHPaddingOverride, int titleFontIdOverride, int pageStartOverride,
                         int valueFontIdOverride, bool graySubtitle, int subtitleGapOverride) const {
  // [2026-11-12 语言页选中框内边距 +10] selectionHPaddingOverride > 0 时覆盖全主题默认
  //   hPaddingInSelection(8px), 仅影响本次调用(调用方: LanguageSelectActivity 传 18);
  //   不传(-1)时行为与旧版完全一致, 其它所有列表(设置/文件浏览器/书签等)不受影响。
  const int selPad =
      (selectionHPaddingOverride > 0) ? selectionHPaddingOverride : hPaddingInSelection;
  const int rowH = (rowHeightOverride >= 0)
                      ? rowHeightOverride
                      : ((rowSubtitle != nullptr) ? LyraMetrics::values.listWithSubtitleRowHeight
                                                 : LyraMetrics::values.listRowHeight);
  int pageItems = rowH > 0 ? std::max(1, rect.height / rowH) : 1;

  // [2026-11-14 e39p1_touch] 视口页首项(须在滚动条 / 高亮 / 列表循环之前算好):
  //   默认仍由 selectedIndex 推导; 滑动翻页时由 Activity::listPageStart() 传入独立视口。
  const int pageStartIndex = (pageStartOverride >= 0) ? pageStartOverride
                                                      : selectedIndex / pageItems * pageItems;

  const int totalPages = (itemCount + pageItems - 1) / pageItems;
  if (totalPages > 1) {
    const int scrollAreaHeight = rect.height;

    // Draw scroll bar
    const int scrollBarHeight = (scrollAreaHeight * pageItems) / itemCount;
    const int currentPage = pageStartIndex / pageItems;
    const int scrollBarY = rect.y + ((scrollAreaHeight - scrollBarHeight) * currentPage) / (totalPages - 1);
    const int scrollBarX = rect.x + rect.width - LyraMetrics::values.scrollBarRightOffset;
    renderer.drawLine(scrollBarX, rect.y, scrollBarX, rect.y + scrollAreaHeight, true);
    renderer.fillRect(scrollBarX - LyraMetrics::values.scrollBarWidth, scrollBarY, LyraMetrics::values.scrollBarWidth,
                      scrollBarHeight, true);
  }

  // Draw selection
  int contentWidth =
      rect.width -
      (totalPages > 1 ? (LyraMetrics::values.scrollBarWidth + LyraMetrics::values.scrollBarRightOffset) : 1);
  // [2026-11-14] 选中项不在当前显示页时不画选中框(滑动翻页后"选中项仍是原来那一项,
  //   只是暂时看不见")。位置按【相对视口】的行号算, 与下方 itemY 同口径。
  if (selectedIndex >= pageStartIndex && selectedIndex < pageStartIndex + pageItems) {
    // 作用:选中行改为"线框选中"——只描边、不填充,去掉选中背景
    //       调用:drawRoundedRect(x,y,w,h,lineWidth,cornerRadius,state) -> void
    //       参数:x/y/w/h=选中行矩形; lineWidth=1(细边框); cornerRadius=圆角; state=true=画黑边
    renderer.drawRoundedRect(
        rect.x + LyraMetrics::values.contentSidePadding, rect.y + (selectedIndex - pageStartIndex) * rowH,
        contentWidth - LyraMetrics::values.contentSidePadding * 2, rowH, 1, cornerRadius, true);
  }

  int textX = rect.x + LyraMetrics::values.contentSidePadding + selPad;
  int textWidth = contentWidth - LyraMetrics::values.contentSidePadding * 2 - selPad * 2;
  int iconSize;
  if (rowIcon != nullptr) {
    // [2026-11-07] iconSizeOverride 优先: 需要固定图标尺寸的列表(如 EPUB 书签页 24px)
    //   不被"有副标题 → 强制 32px(mainMenuIconSize)"的规则覆盖, 免得图标无谓变大、
    //   还多吃掉 8px 的标题宽度。传了 override 的调用点目前只有 EPUB 书签页。
    iconSize = (iconSizeOverride > 0) ? iconSizeOverride : ((rowSubtitle != nullptr) ? mainMenuIconSize : listIconSize);
    textX += iconSize + selPad;
    textWidth -= iconSize + selPad;
  }

  // Draw all items
  int iconY = (rowSubtitle != nullptr) ? 16 : 10;
  // 自定义图标尺寸时按行高垂直居中(默认 10 保持不变, 不影响其它列表)
  if (iconSizeOverride > 0 && rowIcon != nullptr) iconY = (rowH - iconSize) / 2;
  // 【2026-09-14 修复副标题重叠】有副标题的两行列表项保持 12pt 标题，给副标题留出下方空间；
  //   14pt 标题(lineH~40)在 60px 行高内会与副标题重叠。Settings 等单行大高度列表走 rowValue
  //   而非 rowSubtitle，仍可按 rowH 升档到 NOTOSANS_14。drawSubtitle 用 UI_12_FONT_ID 不变。
  const bool useLargeFont = (rowSubtitle == nullptr) && (rowH >= kSettingsRowFontThreshold);
  // [2026-11-12 语言页标题字体钉死 14pt] titleFontIdOverride != -1 时覆盖 useLargeFont 推断,
  //   仅影响本次调用(调用方: LanguageSelectActivity 传 NOTOSANS_14_FONT_ID)。动机: CJK 整串
  //   回退恒为 flash 烘焙 14pt(main.cpp SIZES=(14,)), 行高 <60 的列表英文走 UI_12(12pt) 会比
  //   同列表中文小一档; 传 override 后英文与中文同字号, 且不随行高阈值(kSettingsRowFontThreshold)
  //   变化而漂移。不传(-1)时行为与旧版完全一致。
  int titleFontId = useLargeFont ? NOTOSANS_14_FONT_ID : UI_12_FONT_ID;
  // 注意: fontId 常量是 #define 负数哈希(fontIds.h, 如 NOTOSANS_14_FONT_ID=-1589315735),
  //   哨兵判等必须用 != -1, 不能写 > 0(会把合法负数 fontId 拒掉)。
  if (titleFontIdOverride != -1) titleFontId = titleFontIdOverride;
  const int valueMaxW = useLargeFont ? kSettingsRowValueWidth : maxListValueWidth;
  // [列表卡顿插桩 2026-10-21] 真机实测最近阅读列表 GFX Time=1652ms(TXT 阅读器同口径 ~305ms), 静态排查
  //   未锁定热点。此处把 drawList 内部拆成 截断(truncatedText, 疑似 O(n^2) 逐字删除重测) / 画字(drawText)
  //   / 图标(drawIconScaledTo 逐像素) 三个累计桶, 与 RecentBooksActivity 的分段日志配合定位。
  uint32_t profTruncMs = 0, profTextMs = 0, profIconMs = 0;
  const uint32_t profStartMs = millis();
  for (int i = pageStartIndex; i < itemCount && i < pageStartIndex + pageItems; i++) {
    const int itemY = rect.y + (i - pageStartIndex) * rowH;
    int rowTextWidth = textWidth;

    // [2026-11-07 书签两行标题] 提前取副标题文本, 供下面两处判定使用:
    //   ① 副标题为空字符串时按【单行】排版(标题垂直居中), 不再"贴顶 + 底部留空";
    //   ② 副标题非空时按【两行】排版(标题贴顶 + 副标题贴底)。
    //   既有唯一的副标题使用者(NetworkModeSelectionActivity: 菜单项说明)副标题恒非空 → 行为不变。
    std::string subtitleText;
    bool hasSubtitleText = false;
    if (rowSubtitle != nullptr) {
      subtitleText = rowSubtitle(i);
      hasSubtitleText = !subtitleText.empty();
    }

    // Draw name
    // [2026-11-23 我的字体] 值列字体可独立覆盖(valueFontIdOverride != -1), 默认跟随标题字号
    //   (旧行为逐字节一致)。两行列表的值列(如"已选择/文件缺失")传 UI_12 缩小一号。
    const int valueFontId = (valueFontIdOverride != -1) ? valueFontIdOverride : titleFontId;
    int valueWidth = 0;
    std::string valueText = "";
    if (rowValue != nullptr) {
      valueText = rowValue(i);
      // 2026-08-22 数值(值列)字号与列表字号档位同步(12pt / 14pt)
      valueText = renderer.truncatedText(valueFontId, valueText.c_str(), valueMaxW);
      valueWidth = renderer.getTextWidth(valueFontId, valueText.c_str()) + selPad;
      rowTextWidth -= valueWidth;
    }

    auto itemName = rowTitle(i);
    uint32_t t0 = millis();  // [列表卡顿插桩 2026-10-21]
    auto item = renderer.truncatedText(titleFontId, itemName.c_str(), rowTextWidth);
    profTruncMs += millis() - t0;

    // [2026-11-24 两行居中排版前置] subtitleGapOverride >= 0 时需要提前知道副标题的真实行高
    //   (标题位置取决于两行块总高), 故把副标题截断 + 字体解析从下方绘制处上移到这里。
    //   解析口径与原处一致: 都用截断后的文本(截断可能加省略号改变字符集)。
    int subFontId = UI_12_FONT_ID;
    int subLineH = 0;
    std::string subtitle;
    if (hasSubtitleText) {
      subtitle = renderer.truncatedText(UI_12_FONT_ID, subtitleText.c_str(), rowTextWidth);
      subFontId = renderer.resolveTextFontId(UI_12_FONT_ID, subtitle.c_str());
      subLineH = renderer.getLineHeight(subFontId);
    }

    // [2026-09-18 fix] CJK 标题经 fallbackFontMap_ 改走 14pt 字体, 其 advanceY 大于拉丁行高;
    //   用 latin 行高(rowH - titleLineH)/2 居中会把中文压到选中行下半部。改用实际绘制字号(回退后)
    //   的行高做垂直居中, 保证中文列表项在选中框内垂直居中。
    const int resolvedTitleFontId = renderer.resolveTextFontId(titleFontId, item.c_str());
    const int resolvedTitleLineH = renderer.getLineHeight(resolvedTitleFontId);
    int textY;
    if (hasSubtitleText) {
      if (subtitleGapOverride >= 0) {
        // [2026-11-24 两行居中排版] 标题行高 + 指定间距 + 副标题行高整块在行内垂直居中:
        //   标题不再贴顶(原 itemY+4, 压着相框上边)、副标题不再贴底(原距底 6px),
        //   中间间距精确等于 subtitleGapOverride(用户需求: 标题与路径间距 20),
        //   省下的行内空间变成行首尾的留白(相框边上的距离增加)。
        const int blockH = resolvedTitleLineH + subtitleGapOverride + subLineH;
        textY = itemY + std::max(0, (rowH - blockH) / 2);
      } else {
        textY = itemY + 4;  // 两行排版(旧行为): 标题置顶, 给副标题让位
      }
    } else {
      textY = itemY + ((rowH - resolvedTitleLineH) / 2);  // 单行排版(无副标题): 垂直居中
    }
    t0 = millis();  // [列表卡顿插桩 2026-10-21]
    renderer.drawText(titleFontId, textX, textY, item.c_str(), true);
    profTextMs += millis() - t0;

    // Apply checkerboard dither to create gray text effect for dimmed items
    if (rowDimmed && rowDimmed(i) && i != selectedIndex) {
      const int titleWidth = renderer.getTextWidth(titleFontId, item.c_str());
      const int lineH = resolvedTitleLineH;  // [2026-09-18 fix] 与居中一致用回退后行高, 覆盖中文真实字形高度
      for (int py = textY; py < textY + lineH; py++)
        for (int px = textX; px < textX + titleWidth; px++)
          if ((px + py) % 2 == 0) renderer.drawPixel(px, py, false);
    }

    if (rowIcon != nullptr) {
      t0 = millis();  // [列表卡顿插桩 2026-10-21]
      UIIcon icon = rowIcon(i);
      // 作用: 取位图 + 原生边长; 32px 无资产(Text/Image/File)时回退 24px, 下面放大绘制。
      int iconNativeSize = 0;
      const uint8_t* iconBitmap = iconForNameSized(icon, iconSize, iconNativeSize);
      if (iconBitmap != nullptr) {
        const int iconX = rect.x + LyraMetrics::values.contentSidePadding + selPad;
        const int iconDrawY = itemY + iconY;
        if (iconNativeSize == iconSize) {
          // 作用: drawIcon(bitmap, x, y, size) -> 画 size×size 的 1bpp 图标(要求 size == 位图真实边长)
          renderer.drawIcon(iconBitmap, iconX, iconDrawY, iconSize);
        } else {
          // 原生 24px 放大到 32px: drawIconScaledTo 逐像素最近邻映射(方向映射与 drawIcon 一致)
          drawIconScaledTo(renderer, iconBitmap, iconX, iconDrawY, iconNativeSize, iconSize);
        }
      }
      profIconMs += millis() - t0;  // [列表卡顿插桩 2026-10-21]
    }

    if (hasSubtitleText) {
      // Draw subtitle: 旧口径贴底边留 6px; subtitleGapOverride >= 0 时紧跟标题(间距=覆盖值)
      // [2026-11-07 中文副标题贴底修正] 中文副标题走 14pt 回退字体(字形高明显大于 latin 12pt):
      //   原按 latin 行高(renderer.getLineHeight(UI_12_FONT_ID))算 y, 中文会溢出行高压到下一行。
      //   改用【解析后真实字体】的行高贴底: 底部恒为 itemY + rowH - 6, 不越界。
      //   [2026-11-24] 截断/解析/行高已上移到标题定位处(subtitle/subFontId/subLineH), 此处直接复用;
      //     两行居中模式下 y = 标题底 + gap, 间距精确可控。
      const int subtitleY = (subtitleGapOverride >= 0)
                                ? textY + resolvedTitleLineH + subtitleGapOverride
                                : itemY + rowH - subLineH - 6;
      renderer.drawText(UI_12_FONT_ID, textX, subtitleY, subtitle.c_str(), true);
      // [2026-11-24 我的字体] graySubtitle=true 时对副标题文字区做棋盘格抖动变灰:
      //   12 号已是设备最小字号(无法再小), 用灰度拉开路径与主标题的层级。
      //   抖动做法与上方 dimmed 项一致; 宽度用解析后真实字体测宽(中文副标题走 14pt 回退)。
      if (graySubtitle) {
        const int subWidth = renderer.getTextWidth(subFontId, subtitle.c_str());
        for (int py = subtitleY; py < subtitleY + subLineH; py++)
          for (int px = textX; px < textX + subWidth; px++)
            if ((px + py) % 2 == 0) renderer.drawPixel(px, py, false);
      }
    }

    // Draw value
    if (!valueText.empty()) {
    if (i == selectedIndex && highlightValue) {
      // 作用:选中项的"值"区域也改线框(描边),不再填充黑底
      //       调用:drawRoundedRect(x,y,w,h,lineWidth,cornerRadius,state)
      renderer.drawRoundedRect(
          rect.x + contentWidth - LyraMetrics::values.contentSidePadding - selPad - valueWidth, itemY,
          valueWidth + selPad, rowH, 1, cornerRadius, true);
    }

      int valueY = textY;
      if (hasSubtitleText) {
        // [2026-11-24] 两行居中排版(subtitleGapOverride>=0)下值列跟随标题顶对齐(旧口径 itemY+16
        //   会与下移后的标题错位); 旧行为保持不变。
        valueY = (subtitleGapOverride >= 0) ? textY : itemY + 16;
      }
      // 作用:值文本取消反白(不再有黑底),统一画成黑色,保证线框选中下仍清晰可读
      //       调用:drawText(font,x,y,text,black) -> void; black=true 表示画黑字
      // 2026-08-22 数值(值列)字号与列表字号档位同步(12pt / 14pt)
      // [2026-11-23] 字号改用 valueFontId(可被 valueFontIdOverride 独立覆盖)。
      renderer.drawText(valueFontId, rect.x + contentWidth - LyraMetrics::values.contentSidePadding - valueWidth,
                        valueY, valueText.c_str(), true);
    }
  }
  // [列表卡顿插桩 2026-10-21] 子段累计: rows=本次画的行数; trunc=truncatedText(疑似 O(n^2) 测宽);
  //   text=标题 drawText; icon=图标绘制; total=整个 drawList 墙钟。未计入桶的剩余时间 = 滚动条/
  //   选中框/副标题/值列等零碎绘制。与 [RBA] render seg 日志对照即可锁定热点段。
  LOG_DBG("UI", "drawList prof: rows=%d trunc=%lums text=%lums icon=%lums total=%lums",
          itemCount < pageItems ? itemCount : pageItems, (unsigned long)profTruncMs, (unsigned long)profTextMs,
          (unsigned long)profIconMs, (unsigned long)(millis() - profStartMs));
}

void LyraTheme::drawButtonHints(GfxRenderer& renderer, const char* btn1, const char* btn2, const char* btn3,
                                const char* btn4) const {
#ifndef ENABLE_E39P1_TOUCH
  if (gpio.hasTouch()) {
    return;
  }
#else
  // [2026-11-13 e39p1_touch] 仅触摸版绘制底部提示条(提示词可点 = 合成对应逻辑按键);
  // 其它 env 保持原有"有触摸就不画"行为, 源码/产物/运行均不受本次改动影响。
#endif
  // [2026-09-07] Show Button Labels 开关: LyraTheme override 了 BaseTheme 的 drawButtonHints,
  //   必须在此重加闸控(BaseTheme 的 SETTINGS.showButtonLabels 检查被 override 绕过, 全关时此 override 仍会画)。
  //   与 BaseTheme::drawButtonHints / BaseTheme::drawSideButtonHints 同步。
  if (!SETTINGS.showButtonLabels) {
    return;
  }

  // [2026-10-13 全局方向] 同 BaseTheme::drawButtonHints: 不再强制 Portrait, 跟随全局方向, 竖屏180 与整屏一同旋转。
  const int pageHeight = renderer.getScreenHeight();
  constexpr int buttonWidth = 80;
  constexpr int smallButtonHeight = 15;
  constexpr int buttonHeight = LyraMetrics::values.buttonHintsHeight;
  constexpr int buttonY = LyraMetrics::values.buttonHintsHeight;  // Distance from bottom
  constexpr int textYOffset = 7;                                  // [2026-08-19] 按键 hint 字号回落 10pt, 基线下移值回 7(12pt 时曾用 13)
  // X3 has wider screen in portrait (528 vs 480), use more spacing
  constexpr int positions[] = {75, 167, 290, 380};
  // [2026-11-18/19 e39p1_42] 4.2" 屏(e39p1_42 / e39p1_42_cn)底部 button hint 每格 X 偏移表
  //   (下标 = slot 0..3 = btn1..btn4, 屏幕左→右; 编译期宏 FREEINK_DEVICE_E39P1_42 守卫,
  //   仅 4.2" 两个 env 生效, 其它 env 全 0 → 产物不变)。演变:
  //   ① 11-18 整行 -15 → ② 11-19 整行再 -6(=-21) → ③ Left/Right 两格再 -6(=-27)
  //   → ④ Left/Right 再 -10(=-37) → ⑤ 仅 Right 再 -5(=-42)。
  //   4.2" LYRA 实际 x = {75,167,290,380} + 表值 = {54,146,253,338}。
#if FREEINK_DEVICE_E39P1_42
  constexpr int slotXOffsets[4] = {-21, -21, -37, -42};
#else
  constexpr int slotXOffsets[4] = {0, 0, 0, 0};
#endif
  const int* buttonPositions = positions;
  const char* labels[] = {btn1, btn2, btn3, btn4};
  
  for (int i = 0; i < 4; i++) {
    const int x = buttonPositions[i] + slotXOffsets[i];
    if (labels[i] != nullptr && labels[i][0] != '\0') {
      // [2026-08-22 去掉按键 hint 的线圈框] 之前 fillRoundedRect(white) + drawRoundedRect(黑边)
      //       形成 4 个独立的按钮小盒子, 在 e-ink B/W 屏上很跳, 截图中用户明确要求"去掉线圈框"。
      //       1-bit e-ink 默认底色就是白, 既不需要 fill 白, 也不再画黑边, 只留居中的 hint 文字。
      //       把这两个调用删除即可, 文字位置/对齐算法(textX/textYOffset)不变。
      // [2026-08-19] 按键 hint 字号: 用户确认回落 10pt(UI_10)
      const int textWidth = renderer.getTextWidth(UI_12_FONT_ID, labels[i]);
      const int textX = x + (buttonWidth - 1 - textWidth) / 2;
      // [2026-09-16] 垂直居中: 在预留的 buttonHintsHeight 带内用"实际绘制字体"的行高居中。
      //   中文(CJK)字形由 fallback 字体(UI_10 对应 NOTOSANSSC_UI_14, 14pt)绘制, 其字号/行高大于同号拉丁字。
      //   之前写死 textYOffset=7 与 getLineHeight(UI_10) 都只量拉丁字, 导致中文底部被屏底裁掉。
      //   这里先 resolve 出真正会落地的字体(中文→14pt CJK), 用其行高在 40px 提示带内垂直居中:
      //   因 drawText 基线 = y + ascender(解析后字体), 以解析后行高居中可保证整段墨迹都落进 [bandTop, bandTop+40],
      //   中英文都不再被屏底裁切。数学上只要 lineH<=buttonY(40) 即必然不溢出(14pt≈20px, 满足)。
      const int resolvedFont = renderer.resolveTextFontId(UI_12_FONT_ID, labels[i]);
      const int bandTop = pageHeight - buttonY;  // 提示带顶边 = pageHeight - buttonHintsHeight
      const int lineH = renderer.getLineHeight(resolvedFont);
      const int textTop = bandTop + ((buttonY - lineH) / 2);
      renderer.drawText(UI_12_FONT_ID, textX, textTop, labels[i]);
    } else {
      // [2026-08-22] small 占位分支也同步去掉 fill+border, 避免空 label 时留一个白色小盒。
      // 占位用途原本是为了让 4 个按钮位置连贯, 现在去掉线圈后与有 label 的格保持视觉一致 —— 不画任何东西。
      (void)buttonPositions;
    }
  }

}

#ifdef ENABLE_E39P1_TOUCH
// [2026-11-13 e39p1_touch] Lyra 命中区: 与本主题 drawButtonHints 绘制几何严格一致 ——
//   同一张坐标表 {75,167,290,380}(Lyra 无 X3 分叉, 单表)、同宽 80、同高 buttonHintsHeight。
//   slot = 硬件位序(0=BACK,1=CONFIRM,2=LEFT,3=RIGHT = mapLabels btn1..btn4)。
Rect LyraTheme::getButtonHintRect(int slot, int screenW, int screenH) const {
  if (slot < 0 || slot > 3) {
    return Rect();  // width=0 → 无效命中区
  }
  constexpr int buttonWidth = 80;
  constexpr int positions[] = {75, 167, 290, 380};
  const int buttonY = LyraMetrics::values.buttonHintsHeight;  // 距屏底距离, 同时作为矩形高
  return Rect(positions[slot], screenH - buttonY, buttonWidth, buttonY);
}
#endif  // ENABLE_E39P1_TOUCH

void LyraTheme::drawSideButtonHints(const GfxRenderer& renderer, const char* topBtn, const char* bottomBtn) const {
  if (gpio.hasTouch()) {
    return;
  }
  // [2026-09-07] Show Button Labels 开关: LyraTheme override 了 BaseTheme::drawSideButtonHints,
  //   必须在此重加闸控(同上, override 绕过基类闸控)。与 BaseTheme::drawSideButtonHints 同步。
  if (!SETTINGS.showButtonLabels) {
    return;
  }

  const int screenWidth = renderer.getScreenWidth();
  constexpr int buttonWidth = LyraMetrics::values.sideButtonHintsWidth;  // Width on screen (height when rotated)
  constexpr int buttonHeight = 78;                                       // Height on screen (width when rotated)
  constexpr int buttonMargin = 0;

  if (gpio.deviceIsX3()) {
    // X3 layout: Up on left side, Down on right side, positioned higher
    constexpr int x3ButtonY = 155;

    if (topBtn != nullptr && topBtn[0] != '\0') {
      renderer.drawRoundedRect(buttonMargin, x3ButtonY, buttonWidth, buttonHeight, 1, cornerRadius, false, true, false,
                               true, true);
      const int textWidth = renderer.getTextWidth(UI_12_FONT_ID, topBtn);
      renderer.drawTextRotated90CW(UI_12_FONT_ID, buttonMargin, x3ButtonY + (buttonHeight + textWidth) / 2, topBtn);
    }

    if (bottomBtn != nullptr && bottomBtn[0] != '\0') {
      const int rightX = screenWidth - buttonWidth;
      renderer.drawRoundedRect(rightX, x3ButtonY, buttonWidth, buttonHeight, 1, cornerRadius, true, false, true, false,
                               true);
      const int textWidth = renderer.getTextWidth(UI_12_FONT_ID, bottomBtn);
      renderer.drawTextRotated90CW(UI_12_FONT_ID, rightX, x3ButtonY + (buttonHeight + textWidth) / 2, bottomBtn);
    }
  } else {
    // X4 layout: Both buttons stacked on right side
    const char* labels[] = {topBtn, bottomBtn};
    const int x = screenWidth - buttonWidth;

    if (topBtn != nullptr && topBtn[0] != '\0') {
      renderer.drawRoundedRect(x, topHintButtonY, buttonWidth, buttonHeight, 1, cornerRadius, true, false, true, false,
                               true);
    }

    if (bottomBtn != nullptr && bottomBtn[0] != '\0') {
      renderer.drawRoundedRect(x, topHintButtonY + buttonHeight + 5, buttonWidth, buttonHeight, 1, cornerRadius, true,
                               false, true, false, true);
    }

    for (int i = 0; i < 2; i++) {
      if (labels[i] != nullptr && labels[i][0] != '\0') {
        const int y = topHintButtonY + (i * buttonHeight) + 5;
        const int textWidth = renderer.getTextWidth(UI_12_FONT_ID, labels[i]);
        renderer.drawTextRotated90CW(UI_12_FONT_ID, x, y + (buttonHeight + textWidth) / 2, labels[i]);
      }
    }
  }
}

void LyraTheme::drawRecentBookCover(GfxRenderer& renderer, Rect rect, const std::vector<RecentBook>& recentBooks,
                                    const int selectorIndex, bool& coverRendered, bool& coverBufferStored,
                                    bool& bufferRestored, std::function<bool()> storeCoverBuffer) const {
  const int tileWidth = rect.width - 2 * LyraMetrics::values.contentSidePadding;
  const int tileHeight = rect.height;
  const int tileY = rect.y;
  const bool hasContinueReading = !recentBooks.empty();
  if (coverWidth == 0) {
    // [2026-08-22] 无封面时的默认封面框宽度: 226*0.6=135, 再按用户要求 +30 → 165
    coverWidth = LyraMetrics::values.homeCoverHeight * 0.6 + kCoverExtraWidth;
  }

  // Draw book card regardless, fill with message based on `hasContinueReading`
  // Draw cover image as background if available (inside the box)
  // Only load from SD on first render, then use stored buffer
  if (hasContinueReading) {
    RecentBook book = recentBooks[0];
    if (!coverRendered) {
      std::string coverPath = book.coverBmpPath;
      bool hasCover = true;
      int tileX = LyraMetrics::values.contentSidePadding;
      if (coverPath.empty()) {
        hasCover = false;
      } else {
        const std::string coverBmpPath = UITheme::getCoverThumbPath(coverPath, LyraMetrics::values.homeCoverHeight);

        // First time: load cover from SD and render
        HalFile file;
        if (Storage.openFileForRead("HOME", coverBmpPath, file)) {
          Bitmap bitmap(file);
          if (bitmap.parseHeaders() == BmpReaderError::Ok) {
            // [2026-08-22] 封面框宽度 = 缩略图真实宽度 + 30(用户要求加宽);
            //   位图本身仍按原宽 imgW 绘制(drawBitmap 不放大), 水平居中 → 左右各 kCoverExtraWidth/2 = 15px 留白。
            const int imgW = bitmap.getWidth();
            coverWidth = imgW + kCoverExtraWidth;
            renderer.drawBitmap(bitmap, tileX + hPaddingInSelection + kCoverExtraWidth / 2,
                                tileY + hPaddingInSelection, imgW, LyraMetrics::values.homeCoverHeight);
          } else {
            // BMP 解析失败(如 PNG/JPG/GIF): 经 CoverImage 按 magic 嗅探直写卡片矩形, 使 TXT 同目录 PNG/JPG 封面也能显示。
            int outW = 0, outH = 0;
            std::vector<uint8_t> dummy;
            const int cardX = tileX + hPaddingInSelection;
            const int cardY = tileY + hPaddingInSelection;
            auto plot = [&](int ox, int oy, bool ink) { renderer.drawPixel(cardX + ox, cardY + oy, ink); };
            if (!CoverImage::decodeTo1bppFromFile(coverBmpPath, coverWidth, LyraMetrics::values.homeCoverHeight, false,
                                                  false, dummy, outW, outH, plot)) {
              hasCover = false;
            }
          }
          file.close();
        }
      }

      // Draw either way
      // [2026-08-19] 用户需求: 封面边框画宽一点(由 1px 描边改为 2px 描边)。
      // drawRect(x, y, w, h, lineWidth, state): lineWidth=线宽(像素), state=true=以"画边"模式渲染(非填充)。
      renderer.drawRect(tileX + hPaddingInSelection, tileY + hPaddingInSelection, coverWidth,
                        LyraMetrics::values.homeCoverHeight, 2, true);

      if (!hasCover) {
        // 无封面时在封面卡片内居中显示 Logo100, 方向与 PNG 参考一致。
        constexpr int kLogoSize = 100;  // 无封面占位 Logo100 显示尺寸(较原 120 略缩, 更协调)
        const int logoX = tileX + hPaddingInSelection + (coverWidth - kLogoSize) / 2;
        const int logoY = tileY + hPaddingInSelection + (LyraMetrics::values.homeCoverHeight - kLogoSize) / 2;
        renderer.drawImage(Logo100, logoX, logoY, kLogoSize, kLogoSize);
      }

      // [2026-08-27] storeCoverBuffer 可能为空 std::function(Home 已不再传真实回调):
      //   空 function 被调用会抛 bad_function_call, 在 -fno-exceptions 下直接 abort, 故先判空。
      if (storeCoverBuffer) {
        coverBufferStored = storeCoverBuffer();
      }
      coverRendered = coverBufferStored;  // Only consider it rendered if we successfully stored the buffer
    }

    // [2026-08-19] 首页最近书籍改为「不可选中」: 不再把历史书卡纳入选择循环(选择循环现在只有底部 6 个功能按钮),
    // 故此处恒不绘制选中线框; selectorIndex 仅保留为兼容基类签名, 显式标记未使用以避免告警。
    (void)selectorIndex;

    int tileX = LyraMetrics::values.contentSidePadding;
    int textWidth = tileWidth - 2 * hPaddingInSelection - LyraMetrics::values.verticalSpacing - coverWidth;

    // [2026-08-22] 书名字号与首页 6 个功能格子标签对齐: drawButtonMenu 里 kLabelFont = NOTOSANS_14_FONT_ID,
    // 故此处也用 NOTOSANS_14_FONT_ID(原 UI_12_FONT_ID, 比 14pt 小一档)。
    // 字重仍保留 BOLD(书名需比作者/进度更突出); notosans14FontFamily 在 main.cpp:185 已注册
    // Regular/Bold/Italic/BoldItalic 四变体, BOLD 可用。
    constexpr int kRecentTitleFont = NOTOSANS_14_FONT_ID;
    auto titleLines = renderer.wrappedText(kRecentTitleFont, book.title.c_str(), textWidth, 3, EpdFontFamily::BOLD);

    auto author = renderer.truncatedText(UI_12_FONT_ID, book.author.c_str(), textWidth);
    const int titleLineHeight = renderer.getLineHeight(kRecentTitleFont);
    // [2026-08-19] 标题 top 与图书封面 top 同一水平线: 封面绘制起点为 tileY + hPaddingInSelection,
    // 故标题也从该 y 开始(顶对齐), 而非原来的垂直居中。
    int titleY = tileY + hPaddingInSelection;
    const int textX = tileX + hPaddingInSelection + coverWidth + LyraMetrics::values.verticalSpacing;
    for (const auto& line : titleLines) {
      renderer.drawText(kRecentTitleFont, textX, titleY, line.c_str(), true, EpdFontFamily::BOLD);
      titleY += titleLineHeight;
    }
    if (!book.author.empty()) {
      titleY += renderer.getLineHeight(UI_12_FONT_ID) / 2;
      renderer.drawText(UI_12_FONT_ID, textX, titleY, author.c_str(), true);
    }

    // [2026-08-19] 已读进度: 百分比文字 + 进度条, 二者都放在「与图书封面底部同一水平线」上。
    // 封面图实际绘制高度 = LyraMetrics::values.homeCoverHeight, 起点 y = tileY + hPaddingInSelection,
    // 故封面 bottom = tileY + hPaddingInSelection + homeCoverHeight。
    {
      const int coverBottom = tileY + hPaddingInSelection + LyraMetrics::values.homeCoverHeight;
      const int barH = 10;                                  // 进度条线宽(像素)
      const int barY = coverBottom - barH;                   // 进度条底边与封面底边对齐 → 视觉上处于同一水平线
      int pct = book.progress;                               // 0-100 已读进度(由阅读器保存进度时写入 RecentBook)
      if (pct < 0) pct = 0;
      if (pct > 100) pct = 100;
      char pctBuf[8];
      snprintf(pctBuf, sizeof(pctBuf), "%d%%", pct);
      const int pctFont = UI_12_FONT_ID;
      const int pctW = renderer.getTextWidth(pctFont, pctBuf);
      const int pctGap = 8;                                 // 进度条与百分比文字间距
      int barW = textWidth - pctW - pctGap;                 // 进度条占文本区剩余宽度
      if (barW < 2) barW = 2;
      const int barX = textX;
      // 作用: drawRect(x, y, w, h, state=true=画黑) 画进度条外框; 无填充时即空槽。
      if (barW >= 8) {
        renderer.drawRect(barX, barY, barW, barH, true);
        const int fillW = barW * pct / 100;                 // 已读部分宽度
        if (fillW > 0) {
          // 作用: fillRect(x, y, w, h, state=true) 以黑色填充已读进度。
          renderer.fillRect(barX, barY, fillW, barH, true);
        }
      }
      // 百分比文字右接进度条, 垂直方向与进度条居中对齐
      const int pctY = barY + (barH - renderer.getLineHeight(pctFont)) / 2;
      renderer.drawText(pctFont, barX + barW + pctGap, pctY, pctBuf, true);
    }
  } else {
    drawEmptyRecents(renderer, rect);
  }
}

void LyraTheme::drawEmptyRecents(const GfxRenderer& renderer, const Rect rect) const {
  // 字号与首页 6 个功能格标签统一为 NOTOSANS_14_FONT_ID(LyraTheme::drawButtonMenu 的 kLabelFont),
  // 让"无最近阅读"占位文案与"Book"等菜单项视觉大小一致。NOTOSANS_14 已注册 BOLD 变体, 加粗安全。
  constexpr int padding = 48;
  renderer.drawText(NOTOSANS_14_FONT_ID, rect.x + padding,
                    rect.y + rect.height / 2 - renderer.getLineHeight(NOTOSANS_14_FONT_ID) - 2, tr(STR_NO_OPEN_BOOK),
                    true, EpdFontFamily::BOLD);
  renderer.drawText(NOTOSANS_14_FONT_ID, rect.x + padding, rect.y + rect.height / 2 + 2, tr(STR_START_READING), true);
}

// 首页菜单网格几何: 渲染(drawButtonMenu)与输入命中(homeMenuCellAtPoint)共用,
// 保证屏上格子与触摸点一一对应。列数/外边距/间距取自 LyraMetrics, 单一数据源。
Rect LyraTheme::homeMenuCellRect(Rect gridRect, int index, int count) const {
  const int cols = LyraMetrics::values.homeMenuGridColumns;
  const int rows = (count + cols - 1) / cols;  // 向上取整, 末行可能不满
  const int outerPad = LyraMetrics::values.homeMenuGridPadding;
  const int gap = LyraMetrics::values.homeMenuGridGap;
  // 先按"占满 gridRect"算出每格的宽/高上限
  // [2026-09-04 临时改动 2x2] 单元格宽/高各自取满, 不再强制正方形。
  //   原实现 side = min(availW, availH): 3 列时 availW(162) 与 availH(161) 几乎相等, 看不出问题;
  //   但 2 列时 availW=252 / availH=161, 取小值导致网格总宽只有 2*161+16=338,
  //   在 552 宽的 gridRect 里左右各空 107px 大片留白, 格子还被压成 161 见方。
  //   改为宽高独立取满后, 每格正好占「横向一半 x 纵向一半」(e39p1: 252 x 161)。
  //   因为宽高都是"减完 padding/gap 再整除"得来的, 网格一定不会溢出 gridRect。
  const int cellW = (gridRect.width - 2 * outerPad - (cols - 1) * gap) / cols;
  const int cellH = (gridRect.height - 2 * outerPad - (rows - 1) * gap) / rows;
  // 整个网格(含 gap)的真实尺寸; 整除余下的零头均分到两侧, 使网格在 gridRect 内居中。
  const int gridW = cols * cellW + (cols - 1) * gap;
  const int gridH = rows * cellH + (rows - 1) * gap;
  const int originX = gridRect.x + (gridRect.width - gridW) / 2;
  const int originY = gridRect.y + (gridRect.height - gridH) / 2;
  const int col = index % cols;
  const int row = index / cols;
  return Rect{originX + col * (cellW + gap), originY + row * (cellH + gap), cellW, cellH};
}

int LyraTheme::homeMenuCellAtPoint(Rect gridRect, int count, int px, int py) const {
  const int cols = LyraMetrics::values.homeMenuGridColumns;
  const int outerPad = LyraMetrics::values.homeMenuGridPadding;
  const int gap = LyraMetrics::values.homeMenuGridGap;
  const int rows = (count + cols - 1) / cols;
  // 必须与 homeMenuCellRect 用完全相同的几何(单元格宽高 + 居中原点), 否则
  // 屏上画出来的格子与可点击区域会错位 —— 这是本函数存在的意义(渲染/命中单一数据源)。
  // [2026-09-04 临时改动 2x2] 与 homeMenuCellRect 同步: 宽高各自取满, 不再是正方形。
  const int cellW = (gridRect.width - 2 * outerPad - (cols - 1) * gap) / cols;
  const int cellH = (gridRect.height - 2 * outerPad - (rows - 1) * gap) / rows;
  const int gridW = cols * cellW + (cols - 1) * gap;
  const int gridH = rows * cellH + (rows - 1) * gap;
  const int originX = gridRect.x + (gridRect.width - gridW) / 2;
  const int originY = gridRect.y + (gridRect.height - gridH) / 2;
  // 快速拒斥: 落在居中后的网格之外直接返回 -1(留白区不响应点击)
  if (px < originX || px >= originX + gridW) return -1;
  if (py < originY || py >= originY + gridH) return -1;
  // 作用: 由触摸坐标反推落在第几行第几列(落在 gap 间隙里时向下取整, 归到左侧/上方单元格)
  const int col = (px - originX) / (cellW + gap);
  const int row = (py - originY) / (cellH + gap);
  if (col < 0 || col >= cols || row < 0 || row >= rows) return -1;
  const int idx = row * cols + col;
  if (idx >= count) return -1;  // 末行空格子
  return idx;
}

void LyraTheme::drawButtonMenu(GfxRenderer& renderer, Rect rect, int buttonCount, int selectedIndex,
                               const std::function<std::string(int index)>& buttonLabel,
                               const std::function<UIIcon(int index)>& rowIcon) const {
  // 首页菜单以网格(e39p1 为 3 列 x 2 行)展示, 占满 rect 剩余空间;
  // 单元格内「放大图标在上 + 换行文字在下」, 整体水平垂直居中。
  const int iconSize = mainMenuIconSize;                          // 旧源位图边长(32, 回退路径用)
  constexpr int kLabelFont = NOTOSANS_14_FONT_ID;                 // 首页菜单标签字号: 14px(比 UI_12 实打实大一档; UI 文案固定英文, 用 Latin 字体无中文方块风险)
  const int labelH = renderer.getLineHeight(kLabelFont);
  const int gapIconText = 6;                                      // 图标与文字块的垂直间距

  for (int i = 0; i < buttonCount; ++i) {
    const Rect cell = homeMenuCellRect(rect, i, buttonCount);
    const bool selected = selectedIndex == i;

    // --- 线框矩形: 在单元格基础上四周各内缩 kHomeCellInset ------------------
    // 相邻两格的可见间距 = homeMenuGridGap(16) + 2 * kHomeCellInset(4) = 24px,
    // 这样上下左右相邻的格子之间就有明确留白, 不会再糊成一片。
    const int fx = cell.x + kHomeCellInset;
    const int fy = cell.y + kHomeCellInset;
    const int fw = cell.width - 2 * kHomeCellInset;
    const int fh = cell.height - 2 * kHomeCellInset;
    if (fw <= 0 || fh <= 0) continue;

    // [2026-08-22 选中样式从"粗线框"切换为"实黑底"] 未选中格保留 1px 黑线框;
    //       选中格改为 fillRoundedRect(整块黑底)+ 图标 / 文字反白, 形态与截图一致。
    //   调用: fillRoundedRect(x,y,w,h,cornerRadius,Color::Black)        — 选中格填黑
    //         drawRoundedRect(x,y,w,h,lineWidth,cornerRadius,state=true) — 未选中描黑边
    //   入参: x/y/w/h = 内缩后的线框矩形;
    //         lineWidth = 线宽, 未选中 1px; cornerRadius = 圆角(当前 12);
    //         state = true 表示画黑色。
    //   返回值: 无。
    if (selected) {
      renderer.fillRoundedRect(fx, fy, fw, fh, cornerRadius, Color::Black);
    } else {
      renderer.drawRoundedRect(fx, fy, fw, fh, kHomeCellFrameNormal, cornerRadius, true);
    }

    // [2026-09-16 锯齿优化] 优先取 96x96 原生抗锯齿位图(scale=1 直接绘制); 该尺寸
    // 没有对应位图的图标(其他 UIIcon)自动回退旧路径: 32px 位图 x kHomeCellIconScale
    // 最近邻放大。drawIconSize 改为逐格计算, 因为两条路径的 (源边长, 倍数) 组合不同。
    const uint8_t* iconBitmap = nullptr;
    int iconSrcSize = 0;
    int iconScale = 1;
    if (rowIcon != nullptr) {
      iconBitmap = iconForName(rowIcon(i), kNativeHomeIconSize);
      if (iconBitmap != nullptr) {
        iconSrcSize = kNativeHomeIconSize;  // 96px 原生, scale=1
      } else {
        iconBitmap = iconForName(rowIcon(i), iconSize);
        iconSrcSize = iconSize;
        iconScale = kHomeCellIconScale;
      }
    }
    const int drawIconSize = iconSrcSize * iconScale;  // 屏上实际边长(两路径均=96)

    // 注意: 原来写成 `const char* label = buttonLabel(i).c_str();` 会让指针指向
    //       语句结束即析构的临时 std::string(悬垂指针), 这里改为先落地成对象。
    const std::string label = buttonLabel(i);

    // 作用: 把标签按线框内宽自动折行, 最多 kHomeCellMaxTextLines 行, 溢出用省略号截断,
    //       彻底解决"文字太多不居中、超出线框"的问题。
    //   调用: wrappedText(fontId, text, maxWidth, maxLines, style) -> std::vector<std::string>
    //   入参: fontId = UI_10; text = 标签原文; maxWidth = 线框内宽减去左右内边距;
    //         maxLines = 2。
    //   返回值: 折行后的每一行文本。
    const int textMaxW = fw - 2 * kHomeCellTextPad;
    const std::vector<std::string> lines = renderer.wrappedText(kLabelFont, label.c_str(), textMaxW,
                                                                kHomeCellMaxTextLines);
    const int textBlockH = static_cast<int>(lines.size()) * labelH;

    // 作用: 计算「图标 + 文字块」的总高, 让整体在线框内垂直居中
    const int contentH = textBlockH + (iconBitmap != nullptr ? (drawIconSize + gapIconText) : 0);
    int top = fy + (fh - contentH) / 2;
    if (top < fy) top = fy;  // 内容比格子还高时至少不越过上边框

    if (iconBitmap != nullptr) {
      const int iconX = fx + (fw - drawIconSize) / 2;  // 图标水平居中
      // [2026-08-22] 选中格已填黑底, 所以 ink=false → 黑底上画反白(白图标); 未选中仍 ink=true。
      // [2026-09-16] 参数由 (32, 3) 改为逐格的 (iconSrcSize, iconScale): 96 原生位图走 (96,1)。
      drawIconScaled(renderer, iconBitmap, iconX, top, iconSrcSize, iconScale, /*ink=*/!selected);
      top += drawIconSize + gapIconText;
    }
    // [2026-08-22] 文字同样按选中取反: drawText 最后一个 ink 参数 true=画黑、false=反白,
    //             选中格黑底上把文字反成白色, 与图标保持一致; 未选中格仍是黑字白底。
    for (const std::string& line : lines) {
      const int lineW = renderer.getTextWidth(kLabelFont, line.c_str());
      renderer.drawText(kLabelFont, fx + (fw - lineW) / 2, top, line.c_str(), !selected);
      top += labelH;
    }
  }
}
