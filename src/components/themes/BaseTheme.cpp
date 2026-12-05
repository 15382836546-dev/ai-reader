#include "BaseTheme.h"

#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <cmath>    // std::cos/std::sin —— drawIndexingPopup 放大镜圆环矢量绘制
#include <cstdint>
#include <cstdio>   // snprintf —— drawIndexingPopup「全书约 N 页」估算行拼接
#include <cstring>  // std::memcmp —— popupTraceMatches 逐字节比对帧缓冲域与 pix 快照
#include <sstream>  // std::istringstream —— wrapPopupText 副标题按词/字断行
#include <string>
#include <vector>   // std::vector<std::string> —— wrapPopupText / 副标题多行

#include "I18n.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"  // [2026-11-30] sdFontSystem.statusBarTitleFontId() —— 状态栏章节标题固定 14pt 复用常驻 14pt SD 实例
#include "components/UITheme.h"
#include "CrossPointSettings.h"  // SETTINGS.showButtonLabels —— "Show Button Labels"开关, 闸控按键提示条绘制
#include "components/icons/bookmark.h"
#include "util/CoverImage.h"  // CoverImage::decodeTo1bppFromFile(PNG/JPG 封面回退直写)
#include "components/icons/wifi.h"  // for WifiIcon（32×32 1bpp，状态栏 Wi-Fi 指示，drawIconScaledTo 缩放绘制）
#include "fontIds.h"

#include <WiFi.h>  // issue #4: WiFi.status()/localIP() 查询 Wi-Fi 开关与信号，状态栏画 Wi-Fi 图标

// Internal constants
namespace {
constexpr int homeMenuMargin = 20;
constexpr int homeMarginTop = 30;
constexpr int subtitleY = 738;
constexpr int bookmarkStatusIconWidth = 16;
constexpr int bookmarkStatusIconHeight = 14;
constexpr int bookmarkStatusIconGap = 4;
constexpr int bookmarkStatusIconTopCrop = 2;

// [2026-11-30 用户指令] 章节标题硬截断: 最多 9 个"字宽单位"(CJK/全角字符 = 1 单位,
//   ASCII 半角 = 0.5 单位, 内部用半单位整数计数避免浮点), 超出部分截断并追加省略号。
//   省略号用 U+2026(0xE2 0x80 0xA6), 与 GfxRenderer::truncatedText 同字符 —— SD 全量
//   字库与 flash 烘焙字库都有该字形。
//   截断后仍会过 renderer.truncatedText(zoneWidth) 二次兜宽度: 中部区域极窄时防溢出,
//   两道截断叠加不会互相破坏(后者只会再截短, 不会再加长)。
std::string capChapterTitleUnits(const std::string& title) {
  constexpr int kMaxHalfUnits = 18;  // 9 个全角字宽 = 18 个半单位
  const char* kEllipsis = "\xe2\x80\xa6";  // U+2026 HORIZONTAL ELLIPSIS
  int halfUnits = 0;
  size_t pos = 0;
  bool truncated = false;
  while (pos < title.size()) {
    const unsigned char c = static_cast<unsigned char>(title[pos]);
    // UTF-8 首字节高位决定字符长度(1~4); 非法/截断序列按 1 字节推进防御(与 truncatedText 同口径)
    size_t len = 1;
    if ((c & 0xE0u) == 0xC0) {
      len = 2;
    } else if ((c & 0xF0u) == 0xE0) {
      len = 3;
    } else if ((c & 0xF8u) == 0xF0) {
      len = 4;
    }
    if (pos + len > title.size()) len = 1;
    // ASCII(<0x80)算半个字宽, 其余(CJK/全角标点/扩展区)算 1 个
    const int unit = (c < 0x80u) ? 1 : 2;
    if (halfUnits + unit > kMaxHalfUnits) {
      truncated = true;
      break;
    }
    halfUnits += unit;
    pos += len;
  }
  if (!truncated) return title;
  return title.substr(0, pos) + kEllipsis;
}

void drawBookmarkStatusIcon(const GfxRenderer& renderer, const int x, const int y) {
  constexpr int bytesPerRow = bookmarkStatusIconWidth / 8;
  for (int row = 0; row < bookmarkStatusIconHeight; ++row) {
    for (int col = 0; col < bookmarkStatusIconWidth; ++col) {
      const uint8_t byte = BookmarkStatusIcon[(row + bookmarkStatusIconTopCrop) * bytesPerRow + col / 8];
      const uint8_t mask = 1U << (7 - (col % 8));
      renderer.drawPixel(x + col, y + row, (byte & mask) != 0);
    }
  }
}

// 作用: 把 srcSize×srcSize 的 1bpp MSB-first 方形位图（bit0=有墨）最近邻缩放绘制到屏上 dstSize×dstSize 区域。
//       源位图（如 WifiIcon 32×32）边长与屏上目标边长不同，GfxRenderer::drawIcon 不能缩放，故用本函数逐像素映射。
//       方向映射与 GfxRenderer::drawIcon 完全一致：源(row,col) -> 屏(srcSize-1-row, col)。
// 【入参】renderer — 墨水屏渲染器；bitmap — 源位图；x,y — 缩放后图标左上角屏幕坐标；
//        srcSize — 源位图边长（如 32）；dstSize — 屏上边长（如 16）。
// 【返回值】无。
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

void BaseTheme::drawBatteryOutline(const GfxRenderer& renderer, int x, int y, int battWidth, int rectHeight) {
  // Top line
  renderer.drawLine(x + 1, y, x + battWidth - 3, y);
  // Bottom line
  renderer.drawLine(x + 1, y + rectHeight - 1, x + battWidth - 3, y + rectHeight - 1);
  // Left line
  renderer.drawLine(x, y + 1, x, y + rectHeight - 2);
  // Battery end
  renderer.drawLine(x + battWidth - 2, y + 1, x + battWidth - 2, y + rectHeight - 2);
  renderer.drawPixel(x + battWidth - 1, y + 3);
  renderer.drawPixel(x + battWidth - 1, y + rectHeight - 4);
  renderer.drawLine(x + battWidth - 0, y + 4, x + battWidth - 0, y + rectHeight - 5);
}

void BaseTheme::drawBatteryLightningBolt(const GfxRenderer& renderer, int boltX, int boltY) {
  // Draw lightning bolt (white/inverted on black fill for visibility)
  renderer.drawLine(boltX + 4, boltY + 0, boltX + 5, boltY + 0, false);
  renderer.drawLine(boltX + 3, boltY + 1, boltX + 4, boltY + 1, false);
  renderer.drawLine(boltX + 2, boltY + 2, boltX + 5, boltY + 2, false);
  renderer.drawLine(boltX + 3, boltY + 3, boltX + 4, boltY + 3, false);
  renderer.drawLine(boltX + 2, boltY + 4, boltX + 3, boltY + 4, false);
  renderer.drawLine(boltX + 1, boltY + 5, boltX + 4, boltY + 5, false);
  renderer.drawLine(boltX + 2, boltY + 6, boltX + 3, boltY + 6, false);
  renderer.drawLine(boltX + 1, boltY + 7, boltX + 2, boltY + 7, false);
}

void BaseTheme::fillBatteryIcon(const GfxRenderer& renderer, Rect rect, uint16_t percentage) const {
  const bool charging = powerManager.isBatteryCharging();

  const int maxFillWidth = rect.width - 5;
  const int fillHeight = rect.height - 4;
  if (maxFillWidth <= 0 || fillHeight <= 0) {
    return;
  }

  if (charging) {
    // 充电中: 整块填充(保证闪电图标完整可见) + 左上角闪电, 保持原视觉不变。
    renderer.fillRect(rect.x + 2, rect.y + 2, maxFillWidth, fillHeight);
    drawBatteryLightningBolt(renderer, rect.x + 4, rect.y + 2);
    return;
  }

  // [2026-11-16 四格式电量显示(用户要求, 判定基准改电压)] —— Classic/RoundedRaff 与 Lyra 主题同规格:
  //   <3.6V    → 亮起 1 格
  //   3.6-3.8V → 亮起 2 格
  //   3.8-4.0V → 亮起 3 格
  //   >=4.0V   → 亮起 4 格(满格)
  //   判定直接读电池电压而非 percentage(标定表改动不影响档位); percentage 形参保留仅为
  //   签名兼容(drawBatteryLeft/Right 调用链不动)。
  // 作用: HalPowerManager::getBatteryMillivolts() -> uint16_t —— 单次读电池电压(mV),
  //       内部 BatteryMonitor::readMillivolts() 按板型自动选 I2C 电量计/M5 PM1/ADC 分压路径。
  (void)percentage;
  const uint16_t mv = powerManager.getBatteryMillivolts();
  const int gap = 1;
  const int blockW = (maxFillWidth - 3 * gap) / 4;  // 四等分块宽(格间留 1px 间隙)
  const int blocks = (mv < 3600) ? 1 : (mv < 3800) ? 2 : (mv < 4000) ? 3 : 4;
  for (int i = 0; i < blocks; ++i) {
    renderer.fillRect(rect.x + 2 + i * (blockW + gap), rect.y + 2, blockW, fillHeight);
  }
}

void BaseTheme::drawBatteryLeft(const GfxRenderer& renderer, Rect rect, const bool showPercentage) const {
  // Left aligned: icon on left, percentage on right (reader mode)
  const uint16_t percentage = powerManager.getBatteryPercentage();
  const int y = rect.y + 6;

  // [PWR-SAVE 2026-08-19] 注释掉百分比文字显示(用户需求: 只留 3 格电池图标, 不显示 xx% 数字)。
  //   保留 showPercentage 形参以免改动 .h 声明; 此处不再绘制百分比文本, 仅下方画 3 格图标。
  // if (showPercentage) {
  //   const auto percentageText = std::to_string(percentage) + "%";
  //   renderer.drawText(UI_12_FONT_ID, rect.x + batteryPercentSpacing + rect.width, rect.y, percentageText.c_str());
  // }

  const Rect iconRect{rect.x, y, rect.width, rect.height};
  drawBatteryOutline(renderer, rect.x, y, rect.width, rect.height);
  fillBatteryIcon(renderer, iconRect, percentage);
}

void BaseTheme::drawBatteryRight(const GfxRenderer& renderer, Rect rect, const bool showPercentage) const {
  // Right aligned: percentage on left, icon on right (UI headers)
  // rect.x is already positioned for the icon (drawHeader calculated it)
  const uint16_t percentage = powerManager.getBatteryPercentage();
  const int y = rect.y + 6;

  // [2026-11-23 用户指令] 标题栏电池左侧恢复电量百分比数字(2026-08-19 曾为省电注释掉)。
  //   [2026-11-23] 字号由 UI_12 改为 UI_10_DIGITS(10pt 数字子集), 减小百分比字面大小。
  //   文字画在电池图标左边(rect.x 为图标左沿), 并与电池图标垂直居中对齐:
  //   drawText 的 y 是文字顶边, 电池图标顶边=y、高=rect.height, 令两者中心线重合 →
  //   textY = y + (rect.height - 该字号行高)/2。这样数字与电池处于同一水平中心线。
  if (showPercentage) {
    const auto percentageText = std::to_string(percentage) + "%";
    const int textWidth = renderer.getTextWidth(UI_10_DIGITS_FONT_ID, percentageText.c_str());
    const int lineH = renderer.getLineHeight(UI_10_DIGITS_FONT_ID);
    const int textY = y + (rect.height - lineH) / 2;
    renderer.drawText(UI_10_DIGITS_FONT_ID, rect.x - textWidth - batteryPercentSpacing, textY, percentageText.c_str());
  }

  const Rect iconRect{rect.x, y, rect.width, rect.height};
  drawBatteryOutline(renderer, rect.x, y, rect.width, rect.height);
  fillBatteryIcon(renderer, iconRect, percentage);
}

void BaseTheme::drawProgressBar(const GfxRenderer& renderer, Rect rect, const size_t current,
                                const size_t total, bool showPercent) const {
  if (total == 0) {
    return;
  }

  // Use 64-bit arithmetic to avoid overflow for large files
  const int percent = static_cast<int>((static_cast<uint64_t>(current) * 100) / total);

  LOG_DBG("UI", "Drawing progress bar: current=%u, total=%u, percent=%d", current, total, percent);
  // Draw outline
  renderer.drawRect(rect.x, rect.y, rect.width, rect.height);

  // Draw filled portion
  const int fillWidth = (rect.width - 4) * percent / 100;
  if (fillWidth > 0) {
    renderer.fillRect(rect.x + 2, rect.y + 2, fillWidth, rect.height - 4);
  }

  // Draw percentage text centered below bar (callers that draw their own label pass showPercent=false)
  if (showPercent) {
    const std::string percentText = std::to_string(percent) + "%";
    renderer.drawCenteredText(UI_12_FONT_ID, rect.y + rect.height + 15, percentText.c_str());
  }
}

void BaseTheme::drawButtonHints(GfxRenderer& renderer, const char* btn1, const char* btn2, const char* btn3,
                                const char* btn4) const {
#ifndef ENABLE_E39P1_TOUCH
  if (gpio.hasTouch()) {
    return;
  }
#else
  // [2026-11-13 e39p1_touch] 仅触摸版绘制底部提示条(提示词可点 = 合成对应逻辑按键);
  // 其它 env 保持原有"有触摸就不画"行为, 源码/产物/运行均不受本次改动影响。
#endif
  // [2026-09-04] Show Button Labels 开关: 关闭时不绘制底部物理按键提示条(全 App 统一入口,
  // 所有 Activity 经 GUI.drawButtonHints 走这里, 故在此一处闸控即可生效)。
  if (!SETTINGS.showButtonLabels) {
    return;
  }

  // [2026-10-13 全局方向] 不再强制 Portrait: 提示条跟随全局 SETTINGS.orientation 渲染(由 main.cpp setup 后统一 applyOrientation),
  //   竖屏180 时与整屏一同旋转(标签由 mapLabels 按反转互换), 保证"所有画面方向一致"。
  const int pageHeight = renderer.getScreenHeight();
  constexpr int buttonWidth = 106;
  constexpr int buttonHeight = BaseMetrics::values.buttonHintsHeight;
  constexpr int buttonY = BaseMetrics::values.buttonHintsHeight;  // Distance from bottom
  constexpr int textYOffset = 7;                                  // Distance from top of button to text baseline
  // X3 has wider screen in portrait (528 vs 480), use more spacing
  constexpr int x4ButtonPositions[] = {25, 130, 245, 350};
  constexpr int x3ButtonPositions[] = {38, 154, 268, 384};
  // [2026-11-18/19 e39p1_42] 4.2" 屏(e39p1_42 / e39p1_42_cn)底部 button hint 每格 X 偏移表
  //   (下标 = slot 0..3 = btn1..btn4; 与 LyraTheme 同步, 演变史见彼处注释;
  //   编译期宏 FREEINK_DEVICE_E39P1_42 守卫, 仅 4.2" 两个 env 生效, 其它 env 全 0)。
#if FREEINK_DEVICE_E39P1_42
  constexpr int slotXOffsets[4] = {-21, -21, -37, -42};
#else
  constexpr int slotXOffsets[4] = {0, 0, 0, 0};
#endif
  const int* buttonPositions = gpio.deviceIsX3() ? x3ButtonPositions : x4ButtonPositions;
  const char* labels[] = {btn1, btn2, btn3, btn4};

  for (int i = 0; i < 4; i++) {
    // Only draw if the label is non-empty
    if (labels[i] != nullptr && labels[i][0] != '\0') {
      const int x = buttonPositions[i] + slotXOffsets[i];
      renderer.fillRect(x, pageHeight - buttonY, buttonWidth, buttonHeight, false);
      renderer.drawRect(x, pageHeight - buttonY, buttonWidth, buttonHeight);
      const int textWidth = renderer.getTextWidth(UI_12_FONT_ID, labels[i]);
      const int textX = x + (buttonWidth - 1 - textWidth) / 2;
      // [2026-09-16] 垂直居中(同 LyraTheme 修复): 先 resolve 出实际绘制字体(中文→CJK fallback),
      //   用其行高在 40px 提示带内居中, 避免中文底部被屏底裁掉。
      const int resolvedFont = renderer.resolveTextFontId(UI_12_FONT_ID, labels[i]);
      const int bandTop = pageHeight - buttonY;
      const int lineH = renderer.getLineHeight(resolvedFont);
      const int textTop = bandTop + ((buttonY - lineH) / 2);
      renderer.drawText(UI_12_FONT_ID, textX, textTop, labels[i]);
    }
  }
}

#ifdef ENABLE_E39P1_TOUCH
// [2026-11-13 e39p1_touch] 底部按键提示条命中区(默认实现): 与 drawButtonHints 的绘制几何
//   严格一致 —— 同一张坐标表(x4 {25,130,245,350} / x3 {38,154,268,384})、同宽 106、同高
//   buttonHintsHeight(40)。slot = 硬件位序(0=BACK,1=CONFIRM,2=LEFT,3=RIGHT, 与 mapLabels
//   btn1..btn4 屏幕左→右一一对应)。width<=0 表示该 slot 无命中区(MappedInputManager 跳过)。
//   子主题(Lyra/RoundedRaff)布局不同, 各自 override 覆盖。
Rect BaseTheme::getButtonHintRect(int slot, int screenW, int screenH) const {
  if (slot < 0 || slot > 3) {
    return Rect();  // width=0 → 无效命中区
  }
  constexpr int buttonWidth = 106;
  constexpr int x4ButtonPositions[] = {25, 130, 245, 350};
  constexpr int x3ButtonPositions[] = {38, 154, 268, 384};
  const int* buttonPositions = gpio.deviceIsX3() ? x3ButtonPositions : x4ButtonPositions;
  const int buttonY = BaseMetrics::values.buttonHintsHeight;  // 距屏底距离, 同时作为矩形高
  return Rect(buttonPositions[slot], screenH - buttonY, buttonWidth, buttonY);
}
#endif  // ENABLE_E39P1_TOUCH

void BaseTheme::drawSideButtonHints(const GfxRenderer& renderer, const char* topBtn, const char* bottomBtn) const {
  if (gpio.hasTouch()) {
    return;
  }
  // [2026-09-04] Show Button Labels 开关: 关闭时不绘制侧边物理按键提示条(与 drawButtonHints 同策略)。
  if (!SETTINGS.showButtonLabels) {
    return;
  }

  const int screenWidth = renderer.getScreenWidth();
  constexpr int buttonWidth = BaseMetrics::values.sideButtonHintsWidth;  // Width on screen (height when rotated)
  constexpr int buttonHeight = 80;                                       // Height on screen (width when rotated)
  constexpr int buttonMargin = 4;

  if (gpio.deviceIsX3()) {
    // X3 layout: Up on left side, Down on right side, positioned higher
    constexpr int x3ButtonY = 155;

    if (topBtn != nullptr && topBtn[0] != '\0') {
      const int leftX = buttonMargin;
      renderer.drawRect(leftX, x3ButtonY, buttonWidth, buttonHeight);
      const int textWidth = renderer.getTextWidth(UI_12_FONT_ID, topBtn);
      const int textHeight = renderer.getTextHeight(UI_12_FONT_ID);
      const int textX = leftX + (buttonWidth - textHeight) / 2;
      const int textY = x3ButtonY + (buttonHeight + textWidth) / 2;
      renderer.drawTextRotated90CW(UI_12_FONT_ID, textX, textY, topBtn);
    }

    if (bottomBtn != nullptr && bottomBtn[0] != '\0') {
      const int rightX = screenWidth - buttonMargin - buttonWidth;
      renderer.drawRect(rightX, x3ButtonY, buttonWidth, buttonHeight);
      const int textWidth = renderer.getTextWidth(UI_12_FONT_ID, bottomBtn);
      const int textHeight = renderer.getTextHeight(UI_12_FONT_ID);
      const int textX = rightX + (buttonWidth - textHeight) / 2;
      const int textY = x3ButtonY + (buttonHeight + textWidth) / 2;
      renderer.drawTextRotated90CW(UI_12_FONT_ID, textX, textY, bottomBtn);
    }
  } else {
    // X4 layout: Both buttons stacked on right side
    constexpr int topButtonY = 345;
    const char* labels[] = {topBtn, bottomBtn};
    const int x = screenWidth - buttonMargin - buttonWidth;

    if (topBtn != nullptr && topBtn[0] != '\0') {
      renderer.drawLine(x, topButtonY, x + buttonWidth - 1, topButtonY);
      renderer.drawLine(x, topButtonY, x, topButtonY + buttonHeight - 1);
      renderer.drawLine(x + buttonWidth - 1, topButtonY, x + buttonWidth - 1, topButtonY + buttonHeight - 1);
    }

    if ((topBtn != nullptr && topBtn[0] != '\0') || (bottomBtn != nullptr && bottomBtn[0] != '\0')) {
      renderer.drawLine(x, topButtonY + buttonHeight, x + buttonWidth - 1, topButtonY + buttonHeight);
    }

    if (bottomBtn != nullptr && bottomBtn[0] != '\0') {
      renderer.drawLine(x, topButtonY + buttonHeight, x, topButtonY + 2 * buttonHeight - 1);
      renderer.drawLine(x + buttonWidth - 1, topButtonY + buttonHeight, x + buttonWidth - 1,
                        topButtonY + 2 * buttonHeight - 1);
      renderer.drawLine(x, topButtonY + 2 * buttonHeight - 1, x + buttonWidth - 1, topButtonY + 2 * buttonHeight - 1);
    }

    for (int i = 0; i < 2; i++) {
      if (labels[i] != nullptr && labels[i][0] != '\0') {
        const int y = topButtonY + i * buttonHeight;
        const int textWidth = renderer.getTextWidth(UI_12_FONT_ID, labels[i]);
        const int textHeight = renderer.getTextHeight(UI_12_FONT_ID);
        const int textX = x + (buttonWidth - textHeight) / 2;
        const int textY = y + (buttonHeight + textWidth) / 2;
        renderer.drawTextRotated90CW(UI_12_FONT_ID, textX, textY, labels[i]);
      }
    }
  }
}

int BaseTheme::getListRowStep(bool hasSubtitle) const {
  int rowHeight = (hasSubtitle) ? BaseMetrics::values.listWithSubtitleRowHeight : BaseMetrics::values.listRowHeight;
  return rowHeight;
}

int BaseTheme::getListPageItems(int contentHeight, bool hasSubtitle) const {
  const int rowStep = getListRowStep(hasSubtitle);
  if (rowStep <= 0) return 1;
  return std::max(1, contentHeight / rowStep);
}

void BaseTheme::drawList(const GfxRenderer& renderer, Rect rect, int itemCount, int selectedIndex,
                         const std::function<std::string(int index)>& rowTitle,
                         const std::function<std::string(int index)>& rowSubtitle,
                         const std::function<UIIcon(int index)>& rowIcon,
                         const std::function<std::string(int index)>& rowValue, bool highlightValue,
                         const std::function<bool(int index)>& rowDimmed, int rowHeightOverride, int iconSizeOverride,
                         int selectionHPaddingOverride, int titleFontIdOverride, int pageStartOverride,
                         int valueFontIdOverride, bool graySubtitle, int subtitleGapOverride) const {
  (void)iconSizeOverride;
  (void)selectionHPaddingOverride;  // BaseTheme 默认实现不支持自定义选中内边距(当前主题为 Lyra)
  (void)titleFontIdOverride;        // BaseTheme 默认实现不支持自定义标题字体(当前主题为 Lyra)
  (void)valueFontIdOverride;        // BaseTheme 默认实现不支持自定义值列字体(当前主题为 Lyra)
  (void)graySubtitle;               // BaseTheme 默认实现不支持副标题灰化(当前主题为 Lyra)
  (void)subtitleGapOverride;        // BaseTheme 默认实现不支持两行间距覆盖(两行居中排版在 LyraTheme 实现)
  int rowHeight = (rowHeightOverride >= 0)
                      ? rowHeightOverride
                      : ((rowSubtitle != nullptr) ? BaseMetrics::values.listWithSubtitleRowHeight
                                                  : BaseMetrics::values.listRowHeight);
  int pageItems = rowHeight > 0 ? std::max(1, rect.height / rowHeight) : 1;

  const int totalPages = (itemCount + pageItems - 1) / pageItems;
  if (totalPages > 1) {
    constexpr int indicatorWidth = 20;
    constexpr int arrowSize = 6;
    constexpr int margin = 15;  // Offset from right edge

    const int centerX = rect.x + rect.width - indicatorWidth / 2 - margin;
    const int indicatorTop = rect.y;  // Offset to avoid overlapping side button hints
    const int indicatorBottom = rect.y + rect.height - arrowSize;

    // Draw up arrow at top (^) - narrow point at top, wide base at bottom
    for (int i = 0; i < arrowSize; ++i) {
      const int lineWidth = 1 + i * 2;
      const int startX = centerX - i;
      renderer.drawLine(startX, indicatorTop + i, startX + lineWidth - 1, indicatorTop + i);
    }

    // Draw down arrow at bottom (v) - wide base at top, narrow point at bottom
    for (int i = 0; i < arrowSize; ++i) {
      const int lineWidth = 1 + (arrowSize - 1 - i) * 2;
      const int startX = centerX - (arrowSize - 1 - i);
      renderer.drawLine(startX, indicatorBottom - arrowSize + 1 + i, startX + lineWidth - 1,
                        indicatorBottom - arrowSize + 1 + i);
    }
  }

  // [2026-11-14 e39p1_touch] 视口页首项: 默认仍由 selectedIndex 推导; 滑动翻页时由
  //   Activity::listPageStart() 传入独立视口, 选中项可以停留在别的页。
  const int pageStartIndex = (pageStartOverride >= 0) ? pageStartOverride
                                                      : selectedIndex / pageItems * pageItems;

  // Draw selection —— 只有选中项【就在当前显示页内】时才画高亮, 否则这一页整页无高亮
  //   (用户要的"滑到下一页, 原来选中的 Language 仍是选中项, 只是暂时看不见")。
  int contentWidth = rect.width - 5;
  if (selectedIndex >= pageStartIndex && selectedIndex < pageStartIndex + pageItems) {
    renderer.fillRect(rect.x, rect.y + (selectedIndex - pageStartIndex) * rowHeight - 2, rect.width, rowHeight);
  }
  constexpr int minValueGap = 10;

  // Draw all items
  for (int i = pageStartIndex; i < itemCount && i < pageStartIndex + pageItems; i++) {
    const int itemY = rect.y + (i - pageStartIndex) * rowHeight;

    int rowTextWidth = contentWidth - BaseMetrics::values.contentSidePadding * 2;
    std::string valueText;
    if (rowValue != nullptr) {
      valueText = rowValue(i);
      if (!valueText.empty()) {
        int maxValW = std::max(0, rowTextWidth - 40 - minValueGap);
        // [2026-08-19] 数值(值列)字号 UI_10→UI_12: 列表右侧数值放大更易读
        valueText = renderer.truncatedText(UI_12_FONT_ID, valueText.c_str(), maxValW);
        int valueWidth = renderer.getTextWidth(UI_12_FONT_ID, valueText.c_str()) + minValueGap;
        rowTextWidth -= valueWidth;
      }
    }

    auto itemName = rowTitle(i);
    // [2026-08-19] 列表项(名称)字号 UI_10→UI_12: 与值列(已是 UI_12)一致, 设置等长列表更易读
    auto font = UI_12_FONT_ID;
    auto item = renderer.truncatedText(font, itemName.c_str(), rowTextWidth);
    renderer.drawText(font, rect.x + BaseMetrics::values.contentSidePadding, itemY, item.c_str(), i != selectedIndex);

    // Apply checkerboard dither to create gray text effect for dimmed items
    if (rowDimmed && rowDimmed(i) && i != selectedIndex) {
      const int titleWidth = renderer.getTextWidth(font, item.c_str());
      const int lineH = renderer.getLineHeight(font);
      const int tx = rect.x + BaseMetrics::values.contentSidePadding;
      for (int py = itemY; py < itemY + lineH; py++)
        for (int px = tx; px < tx + titleWidth; px++)
          if ((px + py) % 2 == 0) renderer.drawPixel(px, py, false);
    }

    if (rowSubtitle != nullptr) {
      std::string subtitleText = rowSubtitle(i);
      if (!subtitleText.empty()) {
        auto subtitle = renderer.truncatedText(UI_12_FONT_ID, subtitleText.c_str(), rowTextWidth);
        renderer.drawText(UI_12_FONT_ID, rect.x + BaseMetrics::values.contentSidePadding, itemY + 22, subtitle.c_str(),
                          i != selectedIndex);
      }
    }

    if (!valueText.empty()) {
      const auto valueTextWidth = renderer.getTextWidth(UI_12_FONT_ID, valueText.c_str());
      int valueY = itemY;
      if (rowSubtitle != nullptr) {
        valueY = itemY + 10;
      }
      // [2026-08-19] 数值(值列)字号 UI_10→UI_12
      renderer.drawText(UI_12_FONT_ID, rect.x + contentWidth - BaseMetrics::values.contentSidePadding - valueTextWidth,
                        valueY, valueText.c_str(), i != selectedIndex);
    }
  }
}

void BaseTheme::drawHeader(const GfxRenderer& renderer, Rect rect, const char* title, const char* subtitle,
                           bool /*titleVerticallyCentered*/) const {
  // Hide last battery draw
  constexpr int maxBatteryWidth = 80;
  renderer.fillRect(rect.x + rect.width - maxBatteryWidth, rect.y + 5, maxBatteryWidth,
                    BaseMetrics::values.batteryHeight + 10, false);

  const bool showBatteryPercentage =
      SETTINGS.hideBatteryPercentage != CrossPointSettings::HIDE_BATTERY_PERCENTAGE::HIDE_ALWAYS;
  // Position icon at right edge, drawBatteryRight will place text to the left
  const int batteryX = rect.x + rect.width - 12 - BaseMetrics::values.batteryWidth;
  drawBatteryRight(renderer,
                   Rect{batteryX, rect.y + 5, BaseMetrics::values.batteryWidth, BaseMetrics::values.batteryHeight},
                   showBatteryPercentage);

  if (title) {
    int padding = rect.width - batteryX + BaseMetrics::values.batteryWidth;
    // [2026-08-19] activity 标题字号 UI_12→NOTOSANS_14: 标题放大(复用已注册的 14pt 无衬线)
    auto truncatedTitle = renderer.truncatedText(NOTOSANS_14_FONT_ID, title,
                                                 rect.width - padding * 2 - BaseMetrics::values.contentSidePadding * 2,
                                                 EpdFontFamily::BOLD);
    renderer.drawCenteredText(NOTOSANS_14_FONT_ID, rect.y + 5, truncatedTitle.c_str(), true, EpdFontFamily::BOLD);
  }

  if (subtitle) {
    auto truncatedSubtitle = renderer.truncatedText(
        UI_12_FONT_ID, subtitle, rect.width - BaseMetrics::values.contentSidePadding * 2, EpdFontFamily::REGULAR);
    int truncatedSubtitleWidth = renderer.getTextWidth(UI_12_FONT_ID, truncatedSubtitle.c_str());
    renderer.drawText(UI_12_FONT_ID,
                      rect.x + rect.width - BaseMetrics::values.contentSidePadding - truncatedSubtitleWidth, subtitleY,
                      truncatedSubtitle.c_str(), true);
  }
}

void BaseTheme::drawSubHeader(const GfxRenderer& renderer, Rect rect, const char* label, const char* rightLabel) const {
  constexpr int maxListValueWidth = 200;

  int currentX = rect.x + BaseMetrics::values.contentSidePadding;
  int rightSpace = BaseMetrics::values.contentSidePadding;
  if (rightLabel) {
    auto truncatedRightLabel =
        renderer.truncatedText(UI_12_FONT_ID, rightLabel, maxListValueWidth, EpdFontFamily::REGULAR);
    int rightLabelWidth = renderer.getTextWidth(UI_12_FONT_ID, truncatedRightLabel.c_str());
    renderer.drawText(UI_12_FONT_ID, rect.x + rect.width - BaseMetrics::values.contentSidePadding - rightLabelWidth,
                      rect.y + 7, truncatedRightLabel.c_str());
    rightSpace += rightLabelWidth + 10;
  }

  auto truncatedLabel = renderer.truncatedText(
      UI_12_FONT_ID, label, rect.width - BaseMetrics::values.contentSidePadding - rightSpace, EpdFontFamily::REGULAR);
  renderer.drawText(UI_12_FONT_ID, currentX, rect.y, truncatedLabel.c_str(), true, EpdFontFamily::REGULAR);
}

void BaseTheme::drawTabBar(const GfxRenderer& renderer, const Rect rect, const std::vector<TabInfo>& tabs,
                           bool selected) const {
  constexpr int underlineHeight = 2;  // Height of selection underline
  constexpr int underlineGap = 4;     // Gap between text and underline

  const int lineHeight = renderer.getLineHeight(UI_12_FONT_ID);

  int currentX = rect.x + BaseMetrics::values.contentSidePadding;

  for (const auto& tab : tabs) {
    const int textWidth =
        renderer.getTextWidth(UI_12_FONT_ID, tab.label, tab.selected ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);

    // Draw underline for selected tab
    if (tab.selected) {
      if (selected) {
        renderer.fillRect(currentX - 3, rect.y, textWidth + 6, lineHeight + underlineGap);
      } else {
        renderer.fillRect(currentX, rect.y + lineHeight + underlineGap, textWidth, underlineHeight);
      }
    }

    // Draw tab label
    renderer.drawText(UI_12_FONT_ID, currentX, rect.y, tab.label, !(tab.selected && selected),
                      tab.selected ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);

    currentX += textWidth + BaseMetrics::values.tabSpacing;
  }
}

bool BaseTheme::tabIndexFromPoint(const GfxRenderer& renderer, const Rect rect, const std::vector<TabInfo>& tabs,
                                  const int x, const int y, int& index) const {
  if (tabs.empty() || y < rect.y || y >= rect.y + rect.height) {
    return false;
  }

  int currentX = rect.x + BaseMetrics::values.contentSidePadding;
  for (size_t i = 0; i < tabs.size(); i++) {
    const auto& tab = tabs[i];
    const int textWidth =
        renderer.getTextWidth(UI_12_FONT_ID, tab.label, tab.selected ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
    const int left = (i == 0) ? rect.x : currentX - BaseMetrics::values.tabSpacing / 2;
    const int right = currentX + textWidth + BaseMetrics::values.tabSpacing / 2;
    if (x >= left && x < right) {
      index = static_cast<int>(i);
      return true;
    }
    currentX += textWidth + BaseMetrics::values.tabSpacing;
  }

  return false;
}

// Draw the "Recent Book" cover card on the home screen
// TODO: Refactor method to make it cleaner, split into smaller methods
void BaseTheme::drawRecentBookCover(GfxRenderer& renderer, Rect rect, const std::vector<RecentBook>& recentBooks,
                                    const int selectorIndex, bool& coverRendered, bool& coverBufferStored,
                                    bool& bufferRestored, std::function<bool()> storeCoverBuffer) const {
  const bool hasContinueReading = !recentBooks.empty();
  const bool bookSelected = hasContinueReading && selectorIndex == 0;

  // --- Top "book" card for the current title (selectorIndex == 0) ---
  // When there's no cover image, use fixed size (half screen)
  // When there's cover image, adapt width to image aspect ratio, keep height fixed at 400px
  const int baseHeight = rect.height;  // Fixed height (400px)

  int bookWidth, bookX;
  bool hasCoverImage = false;

  if (hasContinueReading && !recentBooks[0].coverBmpPath.empty()) {
    // Try to get actual image dimensions from BMP header
    const std::string coverBmpPath =
        UITheme::getCoverThumbPath(recentBooks[0].coverBmpPath, BaseMetrics::values.homeCoverHeight);

    HalFile file;
    if (Storage.openFileForRead("HOME", coverBmpPath, file)) {
      Bitmap bitmap(file);
      if (bitmap.parseHeaders() == BmpReaderError::Ok) {
        hasCoverImage = true;
        const int imgWidth = bitmap.getWidth();
        const int imgHeight = bitmap.getHeight();

        // Calculate width based on aspect ratio, maintaining baseHeight
        if (imgWidth > 0 && imgHeight > 0) {
          const float aspectRatio = static_cast<float>(imgWidth) / static_cast<float>(imgHeight);
          bookWidth = static_cast<int>(baseHeight * aspectRatio);

          // Ensure width doesn't exceed reasonable limits (max 90% of screen width)
          const int maxWidth = static_cast<int>(rect.width * 0.9f);
          if (bookWidth > maxWidth) {
            bookWidth = maxWidth;
          }
        } else {
          bookWidth = rect.width / 2;  // Fallback
        }
      }
    }
  }

  if (!hasCoverImage) {
    // No cover: use half screen size
    bookWidth = rect.width / 2;
  }

  bookX = rect.x + (rect.width - bookWidth) / 2;
  const int bookY = rect.y;
  const int bookHeight = baseHeight;

  // Bookmark dimensions (used in multiple places)
  const int bookmarkWidth = bookWidth / 8;
  const int bookmarkHeight = bookHeight / 5;
  const int bookmarkX = bookX + bookWidth - bookmarkWidth - 10;
  const int bookmarkY = bookY + 5;

  // Draw book card regardless, fill with message based on `hasContinueReading`
  {
    // Draw cover image as background if available (inside the box)
    // Only load from SD on first render, then use stored buffer

    if (hasContinueReading && !recentBooks[0].coverBmpPath.empty() && !coverRendered) {
      const std::string coverBmpPath =
          UITheme::getCoverThumbPath(recentBooks[0].coverBmpPath, BaseMetrics::values.homeCoverHeight);

      // First time: load cover from SD and render
      HalFile file;
      if (Storage.openFileForRead("HOME", coverBmpPath, file)) {
        Bitmap bitmap(file);
        if (bitmap.parseHeaders() == BmpReaderError::Ok) {
          LOG_DBG("THEME", "Rendering bmp");

          // Draw the cover image (bookWidth and bookHeight already match image aspect ratio)
          renderer.drawBitmap(bitmap, bookX, bookY, bookWidth, bookHeight);

          // Draw border around the card
          renderer.drawRect(bookX, bookY, bookWidth, bookHeight);

          // No bookmark ribbon when cover is shown - it would just cover the art

          // Store the buffer with cover image for fast navigation
          // [2026-08-27] storeCoverBuffer 可能为空 std::function(Home 已不再传真实回调):
          //   空 function 被调用会抛 bad_function_call, 在 -fno-exceptions 下直接 abort, 故先判空。
          if (storeCoverBuffer) {
            coverBufferStored = storeCoverBuffer();
          }
          coverRendered = coverBufferStored;  // Only consider it rendered if we successfully stored the buffer

          // First render: if selected, draw selection indicators now
          if (bookSelected) {
            LOG_DBG("THEME", "Drawing selection");
            renderer.drawRect(bookX + 1, bookY + 1, bookWidth - 2, bookHeight - 2);
            renderer.drawRect(bookX + 2, bookY + 2, bookWidth - 4, bookHeight - 4);
          }
        } else {
          // BMP 解析失败(如 PNG/JPG/GIF): 经 CoverImage 按 magic 嗅探解码为 1bpp, 直写卡片矩形。
          // 这样 TXT 同目录的 PNG/JPG 封面也能显示在「最近图书」卡片里(此前 Bitmap 只认 BMP)。
          int outW = 0, outH = 0;
          std::vector<uint8_t> dummy;  // 直写模式不需要 outBmp
          auto plot = [&](int ox, int oy, bool ink) { renderer.drawPixel(bookX + ox, bookY + oy, ink); };
          if (CoverImage::decodeTo1bppFromFile(coverBmpPath, bookWidth, bookHeight, false, false, dummy, outW, outH,
                                               plot)) {
            LOG_DBG("THEME", "Rendering png/jpg cover: %s", coverBmpPath.c_str());
            renderer.drawRect(bookX, bookY, bookWidth, bookHeight);
            // [2026-08-27] 同上: 空回调先判空, 避免 bad_function_call → abort。
            if (storeCoverBuffer) {
              coverBufferStored = storeCoverBuffer();
            }
            coverRendered = coverBufferStored;
            if (bookSelected) {
              renderer.drawRect(bookX + 1, bookY + 1, bookWidth - 2, bookHeight - 2);
              renderer.drawRect(bookX + 2, bookY + 2, bookWidth - 4, bookHeight - 4);
            }
          }
        }
      }
    }

    if (!bufferRestored && !coverRendered) {
      // No cover image: draw border or fill, plus bookmark as visual flair
      if (bookSelected) {
        renderer.fillRect(bookX, bookY, bookWidth, bookHeight);
      } else {
        renderer.drawRect(bookX, bookY, bookWidth, bookHeight);
      }

      // Draw bookmark ribbon when no cover image (visual decoration)
      if (hasContinueReading) {
        const int notchDepth = bookmarkHeight / 3;
        const int centerX = bookmarkX + bookmarkWidth / 2;

        const int xPoints[5] = {
            bookmarkX,                  // top-left
            bookmarkX + bookmarkWidth,  // top-right
            bookmarkX + bookmarkWidth,  // bottom-right
            centerX,                    // center notch point
            bookmarkX                   // bottom-left
        };
        const int yPoints[5] = {
            bookmarkY,                                // top-left
            bookmarkY,                                // top-right
            bookmarkY + bookmarkHeight,               // bottom-right
            bookmarkY + bookmarkHeight - notchDepth,  // center notch point
            bookmarkY + bookmarkHeight                // bottom-left
        };

        // Draw bookmark ribbon (inverted if selected)
        renderer.fillPolygon(xPoints, yPoints, 5, !bookSelected);
      }
    }

    // If buffer was restored, draw selection indicators if needed
    if (bufferRestored && bookSelected && coverRendered) {
      // Draw selection border (no bookmark inversion needed since cover has no bookmark)
      renderer.drawRect(bookX + 1, bookY + 1, bookWidth - 2, bookHeight - 2);
      renderer.drawRect(bookX + 2, bookY + 2, bookWidth - 4, bookHeight - 4);
    } else if (!coverRendered && !bufferRestored) {
      // Selection border already handled above in the no-cover case
    }
  }

  if (hasContinueReading) {
    const std::string& lastBookTitle = recentBooks[0].title;
    const std::string& lastBookAuthor = recentBooks[0].author;

    // Invert text colors based on selection state:
    // - With cover: selected = white text on black box, unselected = black text on white box
    // - Without cover: selected = white text on black card, unselected = black text on white card

    auto lines = renderer.wrappedText(UI_12_FONT_ID, lastBookTitle.c_str(), bookWidth - 40, 3);

    // Book title text
    int totalTextHeight = renderer.getLineHeight(UI_12_FONT_ID) * static_cast<int>(lines.size());
    if (!lastBookAuthor.empty()) {
      totalTextHeight += renderer.getLineHeight(UI_12_FONT_ID) * 3 / 2;
    }

    // Vertically center the title block within the card
    int titleYStart = bookY + (bookHeight - totalTextHeight) / 2;

    const auto truncatedAuthor = lastBookAuthor.empty()
                                     ? std::string{}
                                     : renderer.truncatedText(UI_12_FONT_ID, lastBookAuthor.c_str(), bookWidth - 40);

    // If cover image was rendered, draw box behind title and author
    if (coverRendered) {
      constexpr int boxPadding = 8;
      // Calculate the max text width for the box
      int maxTextWidth = 0;
      for (const auto& line : lines) {
        const int lineWidth = renderer.getTextWidth(UI_12_FONT_ID, line.c_str());
        if (lineWidth > maxTextWidth) {
          maxTextWidth = lineWidth;
        }
      }
      if (!truncatedAuthor.empty()) {
        const int authorWidth = renderer.getTextWidth(UI_12_FONT_ID, truncatedAuthor.c_str());
        if (authorWidth > maxTextWidth) {
          maxTextWidth = authorWidth;
        }
      }

      const int boxWidth = maxTextWidth + boxPadding * 2;
      const int boxHeight = totalTextHeight + boxPadding * 2;
      const int boxX = rect.x + (rect.width - boxWidth) / 2;
      const int boxY = titleYStart - boxPadding;

      // Draw box (inverted when selected: black box instead of white)
      renderer.fillRect(boxX, boxY, boxWidth, boxHeight, bookSelected);
      // Draw border around the box (inverted when selected: white border instead of black)
      renderer.drawRect(boxX, boxY, boxWidth, boxHeight, !bookSelected);
    }

    for (const auto& line : lines) {
      renderer.drawCenteredText(UI_12_FONT_ID, titleYStart, line.c_str(), !bookSelected);
      titleYStart += renderer.getLineHeight(UI_12_FONT_ID);
    }

    if (!truncatedAuthor.empty()) {
      titleYStart += renderer.getLineHeight(UI_12_FONT_ID) / 2;
      renderer.drawCenteredText(UI_12_FONT_ID, titleYStart, truncatedAuthor.c_str(), !bookSelected);
    }

    // "Continue Reading" label at the bottom
    const int continueY = bookY + bookHeight - renderer.getLineHeight(UI_12_FONT_ID) * 3 / 2;
    if (coverRendered) {
      // Draw box behind "Continue Reading" text (inverted when selected: black box instead of white)
      const char* continueText = tr(STR_CONTINUE_READING);
      const int continueTextWidth = renderer.getTextWidth(UI_12_FONT_ID, continueText);
      constexpr int continuePadding = 6;
      const int continueBoxWidth = continueTextWidth + continuePadding * 2;
      const int continueBoxHeight = renderer.getLineHeight(UI_12_FONT_ID) + continuePadding;
      const int continueBoxX = rect.x + (rect.width - continueBoxWidth) / 2;
      const int continueBoxY = continueY - continuePadding / 2;
      renderer.fillRect(continueBoxX, continueBoxY, continueBoxWidth, continueBoxHeight, bookSelected);
      renderer.drawRect(continueBoxX, continueBoxY, continueBoxWidth, continueBoxHeight, !bookSelected);
      renderer.drawCenteredText(UI_12_FONT_ID, continueY, continueText, !bookSelected);
    } else {
      renderer.drawCenteredText(UI_12_FONT_ID, continueY, tr(STR_CONTINUE_READING), !bookSelected);
    }
  } else {
    // No book to continue reading —— 两行字号统一为 UI_12_FONT_ID, 与 BaseTheme::drawButtonMenu 的"Book"等菜单标签一致
    const int y =
        bookY + (bookHeight - renderer.getLineHeight(UI_12_FONT_ID) - renderer.getLineHeight(UI_12_FONT_ID)) / 2;
    renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_NO_OPEN_BOOK));
    renderer.drawCenteredText(UI_12_FONT_ID, y + renderer.getLineHeight(UI_12_FONT_ID), tr(STR_START_READING));
  }
}

void BaseTheme::drawButtonMenu(GfxRenderer& renderer, Rect rect, int buttonCount, int selectedIndex,
                               const std::function<std::string(int index)>& buttonLabel,
                               const std::function<UIIcon(int index)>& rowIcon) const {
  for (int i = 0; i < buttonCount; ++i) {
    const int tileY = BaseMetrics::values.verticalSpacing + rect.y +
                      static_cast<int>(i) * (BaseMetrics::values.menuRowHeight + BaseMetrics::values.menuSpacing);

    const bool selected = selectedIndex == i;

    if (selected) {
      renderer.fillRect(rect.x + BaseMetrics::values.contentSidePadding, tileY,
                        rect.width - BaseMetrics::values.contentSidePadding * 2, BaseMetrics::values.menuRowHeight);
    } else {
      renderer.drawRect(rect.x + BaseMetrics::values.contentSidePadding, tileY,
                        rect.width - BaseMetrics::values.contentSidePadding * 2, BaseMetrics::values.menuRowHeight);
    }

    std::string labelStr = buttonLabel(i);
    const char* label = labelStr.c_str();
    const int textWidth = renderer.getTextWidth(UI_12_FONT_ID, label);
    const int textX = rect.x + (rect.width - textWidth) / 2;
    const int lineHeight = renderer.getLineHeight(UI_12_FONT_ID);
    const int textY =
        tileY + (BaseMetrics::values.menuRowHeight - lineHeight) / 2;  // vertically centered assuming y is top of text
    // Invert text when the tile is selected, to contrast with the filled background
    renderer.drawText(UI_12_FONT_ID, textX, textY, label, selectedIndex != i);
  }
}

// [2026-10-24] 弹窗副标题换行: 按 maxW 把 text 折成多行。
//   【分词】按空格切分(拉丁按"词"断行, 自然); 单个词超宽则按字符断行(同时覆盖 CJK 无空格场景, 逐字断行)。
//   【入参】renderer —— 只读渲染器(取字号度量); fontId —— 副标题所用字号; text —— 原始提示串; maxW —— 单行最大像素宽。
//   【返回值】std::vector<std::string> —— 折行后的各行(无内容返回空 vector)。
static std::vector<std::string> wrapPopupText(const GfxRenderer& renderer, int fontId, const char* text, int maxW) {
  std::vector<std::string> lines;
  if (!text || text[0] == '\0') return lines;
  std::string line;
  std::istringstream iss(text);
  std::string word;
  while (iss >> word) {
    const std::string candidate = line.empty() ? word : line + " " + word;
    if (renderer.getTextWidth(fontId, candidate.c_str(), EpdFontFamily::REGULAR) <= maxW) {
      line = candidate;  // 当前行还能塞下这个词
    } else {
      if (!line.empty()) { lines.push_back(line); line.clear(); }  // 当前行先压入, 从新行起放该词
      std::string piece;  // 超长词: 逐字符累加, 直到超宽再断行
      for (char c : word) {
        const std::string next = piece + c;
        if (!piece.empty() && renderer.getTextWidth(fontId, next.c_str(), EpdFontFamily::REGULAR) > maxW) {
          lines.push_back(piece);
          piece = std::string(1, c);
        } else {
          piece = next;
        }
      }
      line = piece;
    }
  }
  if (!line.empty()) lines.push_back(line);
  return lines;
}

Rect BaseTheme::drawPopup(const GfxRenderer& renderer, const char* message, bool refresh, const char* subtitle) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int marginX = metrics.popupMarginX;
  const int marginY = metrics.popupMarginY;
  const int frameThickness = metrics.popupFrameThickness;
  const EpdFontFamily::Style popupFontFamily = metrics.popupTextBold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
  // Scale y position proportionally to screen height
  const int y = static_cast<int>(renderer.getScreenHeight() * metrics.popupTopOffsetRatio);
  // [2026-10-24] 可选副标题(subtitle): 用于索引弹窗等"标题 + 解释"双行卡片; 无 subtitle 时
  //   完全保持旧行为(单行弹窗), 向下兼容所有既有调用点。标题沿用主题 bold/regular, 副标题恒为常规体。
  const int titleLineH = renderer.getLineHeight(UI_12_FONT_ID);
  const int titleW = renderer.getTextWidth(UI_12_FONT_ID, message, popupFontFamily);

  // 副标题换行: 按屏幕宽约束(≤0.8 屏宽)折行, 拉丁按词、CJK 按字断行, 避免超宽。
  std::vector<std::string> subLines;
  int subMaxW = 0;
  if (subtitle && subtitle[0] != '\0') {
    subLines = wrapPopupText(renderer, UI_12_FONT_ID, subtitle,
                             static_cast<int>(renderer.getScreenWidth() * 0.8f));
    for (const auto& l : subLines) {
      const int lw = renderer.getTextWidth(UI_12_FONT_ID, l.c_str(), EpdFontFamily::REGULAR);
      if (lw > subMaxW) subMaxW = lw;
    }
  }
  const int gap = subLines.empty() ? 0 : 6;
  const int contentW = std::max(titleW, subMaxW);
  const int w = contentW + marginX * 2;
  const int h = titleLineH + (subLines.empty() ? 0 : gap + titleLineH * static_cast<int>(subLines.size())) + marginY * 2;
  const int x = (renderer.getScreenWidth() - w) / 2;

  // [2026-10-23 toast 重叠修复] ① 先清掉可能驻留帧缓冲的上一个 popup：
  //   popup 宽度随文本变化, 新 popup 的白外框只盖得住自己; 旧 popup 更宽时(如
  //   "INDEX FAILED" -> "INDEXING")两侧旧黑框/旧文字残留在帧缓冲, DU 推屏后新旧重叠。
  //   恢复判定 = 帧缓冲该域与 pix 快照逐字节一致(popupTraceMatches), 一致才用 bg 快照
  //   精确还原画前背景; 不一致说明页面已整页重绘(旧 popup 已被覆盖), 直接跳过。
  if (popupTraceMatches(renderer)) {
    renderer.writeFramebufferRegion(popupTrace_.x, popupTrace_.y, popupTrace_.w, popupTrace_.h,
                                    popupTrace_.buf.get());
  }
  popupTrace_.valid = false;  // 旧记录已消费(无论是否命中恢复), 由本次重新建立

  // [2026-10-23 toast 重叠修复] ② 快照本次 popup 域的画前背景(bg 段)。
  //   域 = 内容 rect 外扩 frameThickness(把白外框连同圆角外的对齐溢出一起罩住)。
  //   越界等异常(read 返回 != need)则本次不跟踪, 行为退回旧版(居中 popup 实际不会越界)。
  const int sx = x - frameThickness;
  const int sy = y - frameThickness;
  const int sw = w + frameThickness * 2;
  const int sh = h + frameThickness * 2;
  const size_t need = renderer.framebufferRegionBytes(sx, sy, sw, sh);
  if (need > 0) {
    if (popupTrace_.cap < need * 3) {  // 三段布局: [bg][pix][cmp], 各 need 字节
      popupTrace_.buf.reset(new uint8_t[need * 3]);
      popupTrace_.cap = need * 3;
    }
    if (renderer.readFramebufferRegion(sx, sy, sw, sh, popupTrace_.buf.get(), need) == need) {
      popupTrace_.x = sx;
      popupTrace_.y = sy;
      popupTrace_.w = sw;
      popupTrace_.h = sh;
      popupTrace_.bytes = need;
      popupTrace_.valid = true;  // 背景已快照; pix 段在下方画完后补
    }
  }

  const bool useRoundedPopup = metrics.popupCornerRadius > 0;
  if (useRoundedPopup) {
    renderer.fillRoundedRect(x - frameThickness, y - frameThickness, w + frameThickness * 2, h + frameThickness * 2,
                             metrics.popupCornerRadius + frameThickness, Color::White);
    renderer.fillRoundedRect(x, y, w, h, metrics.popupCornerRadius, Color::Black);
  } else {
    renderer.fillRect(x - frameThickness, y - frameThickness, w + frameThickness * 2, h + frameThickness * 2, true);
    renderer.fillRect(x, y, w, h, false);
  }

  const int textX = x + (w - titleW) / 2;
  const int textY = y + marginY + metrics.popupTextBaselineOffsetY;
  renderer.drawText(UI_12_FONT_ID, textX, textY, message, metrics.popupTextInverted, popupFontFamily);

  // [2026-10-24] 副标题: 标题下方逐行居中(常规体), 与标题形成视觉层级; 无 subtitle 时整段跳过。
  int subBaseline = textY + titleLineH + gap;
  for (const auto& l : subLines) {
    const int lw = renderer.getTextWidth(UI_12_FONT_ID, l.c_str(), EpdFontFamily::REGULAR);
    const int lx = x + (w - lw) / 2;
    renderer.drawText(UI_12_FONT_ID, lx, subBaseline, l.c_str(), metrics.popupTextInverted, EpdFontFamily::REGULAR);
    subBaseline += titleLineH;
  }

  // [2026-10-23 toast 重叠修复] ③ 快照 popup 最终像素(pix 段, 含白外框/黑框/文字),
  //   供下一次 drawPopup 判定"旧 toast 是否仍驻留帧缓冲"。
  if (popupTrace_.valid) {
    renderer.readFramebufferRegion(sx, sy, sw, sh, popupTrace_.buf.get() + need, need);
  }
  if (refresh) renderer.displayBuffer();
  return Rect{x, y, w, h};
}

// =====================================================================
//  [2026-10-24] drawIndexingPopup —— TXT 阅读器"新建索引"专属弹窗
//  【作用】画一个【白底黑字 + 单层细黑框 + 放大镜图标】的加载提示, 替代通用
//          drawPopup 的"黑底白字小 toast"样式。仅 TXT 阅读器三个索引调用点使用,
//          不影响其它 toast(通用 drawPopup 保持不变)。
//  【入参】renderer —— 只读渲染器; title —— 主标题(如"正在索引");
//          subtitle —— 副标题提示(内部按 0.78 屏宽折行);
//          refresh —— 画完是否 displayBuffer() 推屏(默认 true, 调用方可叠加自己的推屏);
//          bookTitle —— [2026-10-27] 可选书名, 非空时在屏幕顶部居中(margin 30)显示, 超宽截断加 "..."。
//  【返回值】Rect —— 弹窗占用的逻辑矩形(供调用方记录/恢复)。
//  【几何】逻辑视口 480x800; 垂直中心 0.36H(偏上、非正中); 细框线宽 2; 放大镜由
//          drawCircleOutline(drawLine 多段连圆)+ drawLine(柄) 矢量绘制, 零新增位图资产。
//  【背景】调用方(buildPageIndex / render 的 rebuildPending 分支)在调用前已 clearScreen(),
//          故本函数只负责在白页之上画卡片, 无需 toast 重叠快照(popupTrace_)。
// =====================================================================
static void drawCircleOutline(const GfxRenderer& renderer, int cx, int cy, int r, int lineWidth, bool state) {
  // 用 N 段短直线逼近圆(标准 drawLine API, 规避非标准 drawArc 的 xDir/yDir 语义歧义)。
  constexpr int kSegments = 28;
  constexpr float kPi = 3.14159265358979323846f;
  for (int i = 0; i < kSegments; ++i) {
    const float a0 = 2.0f * kPi * i / kSegments;
    const float a1 = 2.0f * kPi * (i + 1) / kSegments;
    const int x0 = cx + static_cast<int>(r * std::cos(a0));
    const int y0 = cy + static_cast<int>(r * std::sin(a0));
    const int x1 = cx + static_cast<int>(r * std::cos(a1));
    const int y1 = cy + static_cast<int>(r * std::sin(a1));
    renderer.drawLine(x0, y0, x1, y1, lineWidth, state);
  }
}

Rect BaseTheme::drawIndexingPopup(const GfxRenderer& renderer, const char* title, const char* subtitle,
                                  bool refresh, const char* bookTitle, int estimatedTotalPages, int builtPages,
                                  int targetPages) const {
  const int fontId = UI_12_FONT_ID;
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();

  // ===== [2026-10-27 v2 整页改版·用户选定 C2-1 样式] 弃白卡片, 改整页排版 =====
  // 设备字库事实: 内置位图字库拉丁最大 18px、CJK UI 仅 14px 一档(main.cpp CROSSPOINT_CJK_FLASH_FONT
  //   段: SC 14pt 单尺寸全 UI 共用), 不存在设计稿里的 100px+ 大字 —— 主标题用 drawTextScaledNN
  //   按 3× 最近邻整数倍放大(14px CJK → 42px / 12px 拉丁 → 36px), 边缘锐利, 与 LyraTheme 图标
  //   32px→96px 3× 放大同款技术。全部元素矢量/字形绘制, BW 安全, 无新增 RAM(全栈上临时量)。

  // 副标题(提示语, 调用方已拼接预计耗时)按 0.78 屏宽折行(与旧版一致)。
  std::vector<std::string> subLines;
  if (subtitle && subtitle[0] != '\0') {
    subLines = wrapPopupText(renderer, fontId, subtitle, static_cast<int>(screenW * 0.78f));
  }

  // --- 顶部书名(margin 30, 加粗居中, 超宽 UTF-8 截断加 "...") ---
  //   作用: getTextWidth/getLineHeight(fontId, ...) — 量测渲染宽度与行高(逻辑 px)。
  const int titleLineH = renderer.getLineHeight(fontId);
  constexpr int kBookTitleMargin = 30;  // 顶部 margin(用户指定 30px, 沿用 v1)
  if (bookTitle && bookTitle[0] != '\0') {
    const int maxW = screenW - 2 * kBookTitleMargin;
    std::string t(bookTitle);
    const int dotsW = renderer.getTextWidth(fontId, "...", EpdFontFamily::BOLD);
    if (renderer.getTextWidth(fontId, t.c_str(), EpdFontFamily::BOLD) + dotsW > maxW) {
      // 按 UTF-8 字符边界回退截断: 先弹尾部续字节(0b10xxxxxx), 再弹 1 个首字节 —— 不切半个汉字
      while (!t.empty() &&
             renderer.getTextWidth(fontId, t.c_str(), EpdFontFamily::BOLD) + dotsW > maxW) {
        while (!t.empty() && (static_cast<unsigned char>(t.back()) & 0xC0) == 0x80) t.pop_back();
        if (!t.empty()) t.pop_back();
      }
      t += "...";
    }
    const int tW = renderer.getTextWidth(fontId, t.c_str(), EpdFontFamily::BOLD);
    renderer.drawText(fontId, screenW / 2 - tW / 2, kBookTitleMargin, t.c_str(), true, EpdFontFamily::BOLD);
  }

  // --- 书名下通栏细线(2px, 左右 margin 60) ---
  const int ruleY = kBookTitleMargin + titleLineH + 14;
  renderer.fillRect(60, ruleY, screenW - 120, 2, true);

  // --- 中央主标题: 3× 最近邻放大(超宽译文自动降 2×/1×, 保证不出屏) ---
  int heroScale = 3;
  int heroW = renderer.getTextWidth(fontId, title, EpdFontFamily::BOLD) * heroScale;
  while (heroScale > 1 && heroW > screenW - 60) {  // 长译文(德/法等)防溢出: 逐级降倍
    --heroScale;
    heroW = renderer.getTextWidth(fontId, title, EpdFontFamily::BOLD) * heroScale;
  }
  const int heroY = static_cast<int>(0.34f * screenH);
  //   作用: drawTextScaledNN(fontId, x, y, text, scale, black, style) — 字形位图逐点 N× 放大绘制。
  renderer.drawTextScaledNN(fontId, screenW / 2 - heroW / 2, heroY, title, heroScale, true,
                            EpdFontFamily::BOLD);
  const int heroBottom = heroY + renderer.getLineHeight(fontId) * heroScale;

  // --- 进度 / 估算行 ---
  //   [2026-10-27 lazy-first] 优先显示「已索引 X 页」(builtPages>0): TXT 后台/分帧构建的实时进度(非估算);
  //   无实时进度(builtPages<=0, 如 EPUB 整本同步构建、或驻留态 pageOffsets 在 SD)时, 回退「全书约 N 页」
  //   (estimatedTotalPages>0)。两种前缀/后缀均 i18n, 兼容各语序。
  if (builtPages > 0) {
    char pagesStr[48] = {0};
    // [2026-11-27 恢复整页索引界面] targetPages>0(跳页协作态)时进度行显示 "N/M"(纯数字, 语言无关,
    //   口径沿用被撤回的 toast: N=调用方传入的"当前页", M=目标总页), 否则维持 i18n "已索引 X 页"。
    if (targetPages > 0) {
      snprintf(pagesStr, sizeof(pagesStr), "%d/%d", builtPages, targetPages);
    } else {
      // 作用: snprintf — 把 "前缀 + 已建页数 + 后缀" 拼进栈缓冲(48B 足够两位数万页级 + 各语言前后缀)。
      snprintf(pagesStr, sizeof(pagesStr), "%s%d%s", tr(STR_INDEXING_BUILT_BEFORE), builtPages,
               tr(STR_INDEXING_BUILT_AFTER));
    }
    const int pagesW = renderer.getTextWidth(fontId, pagesStr, EpdFontFamily::REGULAR);
    renderer.drawText(fontId, screenW / 2 - pagesW / 2, heroBottom + 34, pagesStr, true,
                      EpdFontFamily::REGULAR);
  } else if (estimatedTotalPages > 0) {
    char pagesStr[48] = {0};
    // 作用: snprintf — 把 "前缀 + 估算页数 + 后缀" 拼进栈缓冲(48B 足够两位数万页级 + 各语言前后缀)。
    snprintf(pagesStr, sizeof(pagesStr), "%s%d%s", tr(STR_INDEXING_PAGES_BEFORE), estimatedTotalPages,
             tr(STR_INDEXING_PAGES_AFTER));
    const int pagesW = renderer.getTextWidth(fontId, pagesStr, EpdFontFamily::REGULAR);
    renderer.drawText(fontId, screenW / 2 - pagesW / 2, heroBottom + 34, pagesStr, true,
                      EpdFontFamily::REGULAR);
  }

  // --- 底部提示语(折行居中, 屏底往上 200px 起) ---
  int subY = screenH - 200;
  for (const auto& l : subLines) {
    const int lw = renderer.getTextWidth(fontId, l.c_str(), EpdFontFamily::REGULAR);
    renderer.drawText(fontId, screenW / 2 - lw / 2, subY, l.c_str(), true, EpdFontFamily::REGULAR);
    subY += titleLineH;
  }

  // --- 屏底虚线装饰(每段 10px 实 + 8px 空, 1px 高, 左右 margin 60) ---
  for (int x = 60; x < screenW - 60; x += 18) {
    renderer.fillRect(x, screenH - 120, (screenW - 60 - x) < 10 ? (screenW - 60 - x) : 10, 1, true);
  }

  if (refresh) renderer.displayBuffer();
  return Rect{0, 0, screenW, screenH};  // 整页绘制, 返回全屏矩形(调用方当前未使用返回值)
}

// =====================================================================
//  [2026-11-27 v2 书页快照版式] drawIndexingScreen —— 见 BaseTheme.h 注释。
//  【几何】逻辑视口 WxH; 顶部书名 y=24 → 通栏细线 → 进度行 → 预览区(与正文同边距/行距)
//          → 底部进度条(避让提示条 buttonHintsHeight) → 耗时提示。预览行数由剩余空间
//          自适应(进度条上方留两行), 调用方只管给采样行。
// =====================================================================
Rect BaseTheme::drawIndexingScreen(const GfxRenderer& renderer, const char* title, const char* bookTitle,
                                   int bodyFontId, int lineAdvancePx, int marginLeft,
                                   const std::vector<std::string>* previewLines,
                                   int builtPages, int targetPages, int progressPct,
                                   const char* timeHint, bool refresh) const {
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int lineH = renderer.getLineHeight(bodyFontId);

  // --- 底部几何: 进度条避开提示条区(未画提示条时同样留白, 版式稳定) ---
  const int hintH = BaseMetrics::values.buttonHintsHeight;
  const int barX = 60;
  const int barW = screenW - 2 * barX;
  const int barH = 14;
  const int barY = screenH - hintH - 84;

  // --- 顶部书名(居中, 阅读字体 REGULAR — 与正文同款, 不做任何放大) ---
  int y = 24;
  if (bookTitle && bookTitle[0] != '\0') {
    const int tW = renderer.getTextWidth(bodyFontId, bookTitle, EpdFontFamily::REGULAR);
    renderer.drawText(bodyFontId, screenW / 2 - tW / 2, y, bookTitle, true, EpdFontFamily::REGULAR);
    y += lineH + 10;
  }
  renderer.fillRect(60, y, screenW - 120, 2, true);  // 书名下通栏细线
  y += 16;

  // --- 进度行: "正在索引 4772/5555"(跳页) / "正在索引 p4772"(懒重建), 1-based 与状态栏同口径 ---
  char prog[64] = {0};
  if (targetPages > 0) {
    snprintf(prog, sizeof(prog), "%s %d/%d", title, builtPages, targetPages);
  } else {
    snprintf(prog, sizeof(prog), "%s p%d", title, builtPages);
  }
  const int pW = renderer.getTextWidth(bodyFontId, prog, EpdFontFamily::REGULAR);
  renderer.drawText(bodyFontId, screenW / 2 - pW / 2, y, prog, true, EpdFontFamily::REGULAR);
  y += lineH * 2;  // 进度行与预览之间空一行, 视觉分组

  // --- 正文书页预览: "正在建那页"开头几行(采样自 loop 任务, 这里只读绘制) ---
  //     行数按剩余空间自适应(进度条上方留两行); 空行(段间距)跳过, 预览更紧凑。
  if (previewLines != nullptr) {
    const int previewBottom = barY - lineH * 2;
    for (const auto& l : *previewLines) {
      if (y > previewBottom) break;
      if (l.empty()) continue;
      renderer.drawText(bodyFontId, marginLeft, y, l.c_str(), true, EpdFontFamily::REGULAR);
      y += lineAdvancePx > 0 ? lineAdvancePx : lineH;
    }
  }

  // --- 进度条: drawRect 外框 + 实心比例段(全矢量, BW 刷屏安全); 百分比居中画在条上方 ---
  if (progressPct >= 0) {
    char pct[16] = {0};
    snprintf(pct, sizeof(pct), "%d%%", progressPct);
    const int cW = renderer.getTextWidth(bodyFontId, pct, EpdFontFamily::REGULAR);
    renderer.drawText(bodyFontId, screenW / 2 - cW / 2, barY - lineH - 10, pct, true,
                      EpdFontFamily::REGULAR);
    renderer.drawRect(barX, barY, barW, barH);
    const int fillW = (barW - 4) * progressPct / 100;
    if (fillW > 0) {
      renderer.fillRect(barX + 2, barY + 2, fillW, barH - 4);
    }
  }

  // --- 底部耗时提示(文件大小分档句, 可空) ---
  if (timeHint && timeHint[0] != '\0') {
    const int hW = renderer.getTextWidth(bodyFontId, timeHint, EpdFontFamily::REGULAR);
    renderer.drawText(bodyFontId, screenW / 2 - hW / 2, barY + barH + 14, timeHint, true,
                      EpdFontFamily::REGULAR);
  }

  if (refresh) renderer.displayBuffer();
  return Rect{0, 0, screenW, screenH};
}

// =====================================================================
//  indexingTimeHint / indexingSubtitle —— 索引弹窗副标题, 多阅读器复用。
//  【作用】indexingTimeHint 按文件大小分档返回耗时提示句(指针指向 I18n 常量串, 调用方取址安全);
//          indexingSubtitle 作 drawIndexingPopup 的 subtitle 入参, 保证 TXT / EPUB 索引页一致、单一数据源。
//  【入参】fileSize — 书文件字节数(txt->getFileSize() / epub->getBookSize())。
//  【返回值】indexingTimeHint: 指向 I18n 常量串的 const char*(FAST/MID/SLOW 三档之一);
//           indexingSubtitle: 完整副标题 std::string(现为空串, 见函数内注释)。
const char* BaseTheme::indexingTimeHint(const size_t fileSize) {
  // 分档阈值(实机实测标定, 详见 TxtReaderActivity::indexingHintWithTime 历史):
  //   < 1MB → FAST(几秒); 1~4MB → MID(约半分钟); ≥ 4MB → SLOW(约 1 分钟)。
  constexpr size_t kMidBytes = 1u * 1024u * 1024u;   // 1MB
  constexpr size_t kSlowBytes = 4u * 1024u * 1024u;  // 4MB
  if (fileSize >= kSlowBytes)    return tr(STR_INDEXING_TIME_SLOW);
  if (fileSize >= kMidBytes)     return tr(STR_INDEXING_TIME_MID);
  return tr(STR_INDEXING_TIME_FAST);
}

std::string BaseTheme::indexingSubtitle(const size_t fileSize) const {
  // [2026-10-27 用户指令·去掉"后台索引"提示] 旧副标题("正在后台建立索引, 已建好的部分可直接阅读。" /
  //   "Indexing in the background. You can start reading what's ready.")与现行为不符: 索引已改为
  //   分帧协作构建(进度弹窗期间不可阅读, 每 10% 刷新一次进度), "后台/可直接阅读"的说法会误导。
  //   提示整句移除, 返回空串 —— drawIndexingPopup 对空 subtitle 自动跳过底部折行
  //   (BaseTheme.cpp:981 判空), 界面只留主标题 + 进度行 + 虚线装饰。
  //   fileSize 保留形参以兼容各调用点; 对应 yaml 键已一并删除(I18nKeys.h 经 scripts/gen_i18n.py
  //   重新生成)。indexingTimeHint 保留: 未来若恢复耗时提示可直接复用。
  //   注: 注释里不写字面 STR_* 键名, 防 gen_i18n.py 的裸 token 扫描误判"已使用"。
  (void)fileSize;
  return std::string();
}

// =====================================================================
//  drawLowBatteryPopup —— 低电量弹窗(CMD:LOWBAT 强制触发 / 电池轮询自动触发)。
//  【作用】在白底圆角卡上画: 电池外壳 + 右侧电极 + 内部闪电(7 顶点闭合折线, 经典闪电形) +
//          加粗居中标题(本地化文案) + 底部居中提示行(如"按确认键关闭弹框")。
//          视觉与 drawIndexingPopup(白底黑字 + 单层细黑框)一致, 仅图标不同; 经
//          ActivityManager::setOverlayDrawHook 叠加在所有界面之上(无需单独 Activity)。
//  【入参】renderer —— 只读渲染器(overlay 模式, 回调内自绘后由调用方 displayBuffer 提交);
//          title —— 本地化标题文案(如 tr(STR_BATTERY_LOW));
//          hint —— 底部提示行文案(如 tr(STR_BATTERY_LOW_HINT)), 传 nullptr 则不画提示行;
//          refresh —— 是否立即 displayBuffer()(overlay 模式由 hook 统一提交, 传 true)。
//  【返回值】Rect —— 弹窗所占屏幕矩形(供调用方后续定位/去重)。
// =====================================================================
Rect BaseTheme::drawLowBatteryPopup(const GfxRenderer& renderer, const char* title, const char* hint,
                                    bool refresh) const {
  const int fontId = UI_12_FONT_ID;
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();

  // 标题/提示各自按 0.78 屏宽折行(与 drawPopup / drawIndexingPopup 一致), 兼容长译文(德/法等)。
  std::vector<std::string> titleLines = wrapPopupText(renderer, fontId, title, static_cast<int>(screenW * 0.78f));
  std::vector<std::string> hintLines;
  if (hint && hint[0] != '\0') {
    hintLines = wrapPopupText(renderer, fontId, hint, static_cast<int>(screenW * 0.78f));
  }
  int titleMaxW = 0;
  for (const auto& l : titleLines) {
    const int lw = renderer.getTextWidth(fontId, l.c_str(), EpdFontFamily::BOLD);
    if (lw > titleMaxW) titleMaxW = lw;
  }
  int hintMaxW = 0;
  for (const auto& l : hintLines) {
    const int lw = renderer.getTextWidth(fontId, l.c_str(), EpdFontFamily::REGULAR);
    if (lw > hintMaxW) hintMaxW = lw;
  }
  const int lineH = renderer.getLineHeight(fontId);

  const int iconW = 40, iconH = 22;  // 电池图标逻辑尺寸(px)
  const int mat = 12;                // 黑框相对卡片外缘内缩(白边)
  const int frameW = 2;              // 单层细黑框
  const int pad = 22;                // 框内到内容的留白
  const int gapIcon = 16;            // 图标与标题间距
  const int gapHint = 14;            // 标题与提示行间距

  int contentW = std::max({titleMaxW, hintMaxW, iconW});
  int cardW = contentW + 2 * (mat + pad);
  cardW = std::min(cardW, screenW - 32);  // 不超出屏宽
  const int avail = cardW - 2 * (mat + pad);
  if (avail < titleMaxW) {  // 夹窄后按真实可用宽重折, 保证不溢出
    titleLines = wrapPopupText(renderer, fontId, title, avail);
  }
  if (avail < hintMaxW) {
    hintLines = wrapPopupText(renderer, fontId, hint, avail);
  }

  // 卡片加高: 电池 + 标题 + 提示行(gapHint/titleLineH 各一行)自然撑高, 不再是"图标+一行字"的矮卡。
  const int contentH = iconH + gapIcon + static_cast<int>(titleLines.size()) * lineH +
                       (hintLines.empty() ? 0 : gapHint + static_cast<int>(hintLines.size()) * lineH);
  const int cardH = contentH + 2 * (mat + pad);

  const int cardX = (screenW - cardW) / 2;
  const int cardY = static_cast<int>(0.36f * screenH) - cardH / 2;  // 偏上居中(与索引弹窗一致)

  // 白底 + 细黑框(框内区域先填白, 再描边)
  const int fx = cardX + mat, fy = cardY + mat;
  const int fw = cardW - 2 * mat, fh = cardH - 2 * mat;
  renderer.fillRoundedRect(fx, fy, fw, fh, 8, Color::White);
  renderer.drawRoundedRect(fx, fy, fw, fh, frameW, 8, true);

  const int cx = cardX + cardW / 2;
  const int contentTop = fy + pad;

  // 电池图标: 圆角矩形外壳 + 右侧小电极(nub) + 内部闪电。
  // 闪电 = 经典 7 顶点闭合轮廓(仿 Material flash 图标, 在电池内腔里按 0.72 倍缩放):
  //   P1(6,1)-P2(6,9) 左竖边 → P3(9,9) 右阶 → P4(9,15) 下尖 → P5(15,7) 右上斜 →
  //   P6(12,7) 左阶 → P7(15,1) 右上斜 → 闭合 P7-P1 顶边。
  // 旧版两段折线在屏上只剩一个">"形(2026-10-26 用户截图), 本版换成完整闪电多边形。
  const int bx = cx - iconW / 2;
  const int by = contentTop;
  renderer.drawRoundedRect(bx, by, iconW, iconH, frameW, 3, true);  // 电池外壳
  renderer.fillRect(bx + iconW, by + iconH / 2 - 3, 4, 6, true);    // 右侧电极
  {
    const int ox = bx + 10;  // 闪电原点(内腔 x 居中: 顶点 x 范围 6..15, 中心≈10.5)
    const int oy = by + 3;   // 内腔顶部(shell 2px 线宽下留 3px)
    const int px[7] = {6, 6, 9, 9, 15, 12, 15};
    const int py[7] = {1, 9, 9, 15, 7, 7, 1};
    for (int i = 0; i < 7; ++i) {  // 7 段闭合: P1→P2→...→P7→P1
      const int j = (i + 1) % 7;
      renderer.drawLine(ox + px[i], oy + py[i], ox + px[j], oy + py[j], frameW, true);
    }
  }

  // 标题(黑, 加粗, 居中逐行)
  int titleY = by + iconH + gapIcon;
  for (const auto& l : titleLines) {
    const int lw = renderer.getTextWidth(fontId, l.c_str(), EpdFontFamily::BOLD);
    renderer.drawText(fontId, cx - lw / 2, titleY, l.c_str(), true, EpdFontFamily::BOLD);
    titleY += lineH;
  }

  // 底部提示行(黑, 常规, 居中逐行) —— 如"按确认键关闭弹框"
  if (!hintLines.empty()) {
    int hintY = titleY + gapHint;
    for (const auto& l : hintLines) {
      const int lw = renderer.getTextWidth(fontId, l.c_str(), EpdFontFamily::REGULAR);
      renderer.drawText(fontId, cx - lw / 2, hintY, l.c_str(), true, EpdFontFamily::REGULAR);
      hintY += lineH;
    }
  }

  if (refresh) renderer.displayBuffer();
  return Rect{cardX, cardY, cardW, cardH};
}

// =====================================================================
//  popupTraceMatches —— 判定上一次 popup 是否仍驻留在帧缓冲
//  【作用】drawPopup 画新 toast 前调用: 读帧缓冲中上次 popup 的域, 与 pix 快照逐字节
//          比对。一致 = 期间无整页重绘, 旧 popup 还在帧缓冲(可安全用 bg 还原背景);
//          不一致 = 页面已被 clearScreen+整页重画覆盖(此刻该域是页面内容, 恢复反而
//          会把页面刷坏), 必须跳过。
//  【入参】renderer —— 只读渲染器。
//  【返回值】bool —— true=旧 popup 驻留(调用方可还原 bg); false=跳过恢复。
//  【实现】cmp 段(buf 第三段)复用堆缓冲读回当前像素, 零栈上大数组、零临时堆分配。
// =====================================================================
bool BaseTheme::popupTraceMatches(const GfxRenderer& renderer) const {
  if (!popupTrace_.valid || popupTrace_.bytes == 0 || !popupTrace_.buf) return false;
  uint8_t* cmp = popupTrace_.buf.get() + popupTrace_.bytes * 2;  // 第三段
  if (renderer.readFramebufferRegion(popupTrace_.x, popupTrace_.y, popupTrace_.w, popupTrace_.h, cmp,
                                     popupTrace_.bytes) != popupTrace_.bytes) {
    return false;  // 域越界等异常: 视为不驻留
  }
  const uint8_t* pix = popupTrace_.buf.get() + popupTrace_.bytes;  // 第二段
  return std::memcmp(cmp, pix, popupTrace_.bytes) == 0;
}

void BaseTheme::fillPopupProgress(const GfxRenderer& renderer, const Rect& layout, const int progress) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int barHeight = metrics.popupProgressBarHeight;
  const int barWidth =
      std::max(0, layout.width - metrics.popupMarginX * 2);  // twice the margin in drawPopup to match text width
  const int barX = layout.x + (layout.width - barWidth) / 2;
  const int barY = layout.y + layout.height - metrics.popupMarginY / 2 - barHeight / 2 - 1;
  if (barWidth <= 0 || barHeight <= 0) {
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    return;
  }

  const int scaledProgress = metrics.popupProgressClampPercent ? std::clamp(progress, 0, 100) : progress;
  const int fillWidth = barWidth * scaledProgress / 100;

  if (metrics.popupProgressDrawOutline) {
    renderer.drawRect(barX, barY, barWidth, barHeight, 1, metrics.popupProgressOutlineInverted);
  }
  if (fillWidth > 0) {
    renderer.fillRect(barX, barY, fillWidth, barHeight, metrics.popupProgressFillInverted);
  }

  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

void BaseTheme::drawStatusBar(GfxRenderer& renderer, const float bookProgress, const int currentPage,
                              const int pageCount, std::string title, const int paddingBottom, const int textYOffset,
                              const bool fillMargin, const bool isPageBookmarked, const bool pageCountEstimated,
                              const float chapterProgress) const {
  auto metrics = UITheme::getInstance().getMetrics();
  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  const auto sb = SETTINGS.statusBarSpec();
  const bool showStatusBarTextLane = sb.textLaneVisible(halClock.isAvailable());

  // Draw Progress Text
  const auto screenHeight = renderer.getScreenHeight();
  auto textY = screenHeight - UITheme::getInstance().getStatusBarHeight() - orientedMarginBottom - paddingBottom - 4;

  const int leftClusterX = metrics.statusBarHorizontalMargin + orientedMarginLeft + 1;
  const int rightClusterX = renderer.getScreenWidth() - metrics.statusBarHorizontalMargin - orientedMarginRight;
  int leftClusterWidth = 0;
  int rightClusterWidth = 0;

  // [2026-08-19] 用户需求: 阅读页取消电池与图书名, 当前阅读页数(页号 X/Y)改显示在图书名原本的居中位置。
  // 这里只计算页号字符串, 实际绘制在下方"图书名位置"处(居中), 不再在右上角另绘, 故不占用 rightClusterWidth。
  char progressStr[32] = {0};
  if (sb.showChapterPageCount) {
    // Prefix the page count with "~" while a still-building spine only yields an estimated total.
    // [2026-10-27] 用户需求: 把 "~" 从当前页前(~1/2000)移到总页数前(1/~2000), 即"当前页 / 估算总页数"。
    //   故格式串改为 "%d/%s%d"(当前页 / 前缀 / 总页数), estimatePrefix 非空前置到分母前。
    const char* estimatePrefix = pageCountEstimated ? "~" : "";
    // [2026-10-30] 估算态在总页数后追加 "+", 表示"至少这么多、仍随阅读上探"(用户需求); 与 ~ 前缀叠为 ~N+。
    if (pageCountEstimated) {
      snprintf(progressStr, sizeof(progressStr), "%d/%s%d+", currentPage, estimatePrefix, pageCount);
    } else {
      snprintf(progressStr, sizeof(progressStr), "%d/%s%d", currentPage, estimatePrefix, pageCount);
    }
  }

  // Draw Progress Bar
  if (sb.showsProgressBar()) {
    const int barMarginLeft = fillMargin ? 0 : orientedMarginLeft;
    const int barMarginRight = fillMargin ? 0 : orientedMarginRight;
    const int progressBarMaxWidth = renderer.getScreenWidth() - barMarginLeft - barMarginRight;
    const int progressBarY = renderer.getScreenHeight() - orientedMarginBottom - sb.progressBarHeightPx -
                             paddingBottom + (fillMargin ? 1 : 0);
    size_t progress;
    if (sb.progressBarMode == CrossPointSettings::STATUS_BAR_PROGRESS_BAR::BOOK_PROGRESS) {
      // 全本: 以全书进度计算
      progress = static_cast<size_t>(bookProgress);
    } else {
      // EPUB章进度: EPUB 传入章节页进度(按章计算); 非 EPUB 或预览传入 -1.0f 时,
      // 按需求"非 EPUB 默认按全书"回退到全书进度。
      if (chapterProgress >= 0.0f) {
        progress = static_cast<size_t>(chapterProgress * 100.0f);
      } else {
        progress = (pageCount > 0) ? (static_cast<float>(currentPage) / pageCount) * 100 : 0;
      }
    }
    const int barWidth = progressBarMaxWidth * progress / 100;
    const int barHeight = sb.progressBarHeightPx + (fillMargin ? orientedMarginBottom - 1 : 0);
    renderer.fillRect(barMarginLeft, progressBarY, barWidth, barHeight, true);
  }

  // [2026-08-19] 用户需求: 阅读页取消电池显示(包括 3 格图标), 故此处不再绘制电池。

  // Draw Clock (X3 only — DS3231 RTC)
  if (sb.showsClock() && halClock.isAvailable()) {
    char timeBuf[9];
    if (halClock.formatTime(timeBuf, sizeof(timeBuf), sb.clockUtcOffsetQ, sb.clock12h)) {
      int clockTextWidth = renderer.getTextWidth(UI_12_FONT_ID, timeBuf);
      int clockX = 0;
      // Position to the left or right of the progress text (with a small gap)
      if (sb.clockMode == CrossPointSettings::STATUS_BAR_CLOCK_LEFT) {
        clockX = leftClusterX + leftClusterWidth + (leftClusterWidth > 0 ? 10 : 0);
        leftClusterWidth += clockTextWidth + 10;
      } else if (sb.clockMode == CrossPointSettings::STATUS_BAR_CLOCK_RIGHT) {
        clockX = rightClusterX - rightClusterWidth - (rightClusterWidth > 0 ? 10 : 0) - clockTextWidth;
        rightClusterWidth += clockTextWidth + 10;
      }
      renderer.drawText(UI_12_FONT_ID, clockX, textY, timeBuf);
    }
  }

  // Draw Bookmark
  if (showStatusBarTextLane && isPageBookmarked) {
    const int bookmarkGap = leftClusterWidth > 0 ? bookmarkStatusIconGap : 0;
    const int bookmarkX = leftClusterX + leftClusterWidth + bookmarkGap;
    const int bookmarkY = textY + 5;
    drawBookmarkStatusIcon(renderer, bookmarkX, bookmarkY);
    leftClusterWidth += bookmarkStatusIconWidth + bookmarkGap;
  }

  // [2026-08-19] 用户需求: 取消图书名显示, 改为在图书名原本的居中位置显示当前阅读页数(页号 X/Y)。
  // 纵向位置沿用原图书名(textY 上移 textYOffset), 水平方向在可用宽度内居中。
  if (progressStr[0] != '\0') {
    textY -= textYOffset;
    const int rendererableScreenWidth =
        renderer.getScreenWidth() - (metrics.statusBarHorizontalMargin * 2) - orientedMarginLeft - orientedMarginRight;

    const int titleMarginLeft = 30;
    const int titleMarginRight = 30;

    // 居中于可用区域(去掉左右各 30px 边距); 页号本身很短, 一般不会超宽, 超宽则按可用宽度截断。
    int availableTitleSpace = rendererableScreenWidth - titleMarginLeft - titleMarginRight;
    int titleWidth = renderer.getTextWidth(UI_12_FONT_ID, progressStr);
    if (titleWidth > availableTitleSpace) {
      // 极端情况下页号超宽则截断, 避免越界
      std::string truncated = renderer.truncatedText(UI_12_FONT_ID, progressStr, availableTitleSpace);
      snprintf(progressStr, sizeof(progressStr), "%s", truncated.c_str());
      titleWidth = renderer.getTextWidth(UI_12_FONT_ID, progressStr);
    }

    renderer.drawText(UI_12_FONT_ID,
                      titleMarginLeft + metrics.statusBarHorizontalMargin + orientedMarginLeft +
                          (availableTitleSpace - titleWidth) / 2,
                      textY, progressStr);
  }
}

// [2026-11-23 用户指令] 阅读页专属状态栏: 左=电池图标(加大)+电量百分比, 中=章节名(正文字号,
//   超长省略号截断且绝不越过右侧页码), 右=页码 X/Y。textYOffset 整体上移(阅读页传 10 =
//   离屏底间隙 +10px)。电量百分比在阅读页固定显示, 不受全局"隐藏百分比"设置影响(用户指令)。
// [2026-11-23 迭代11 用户指令] ① 电池图标加大(阅读页固定 28x16, 不随主题 metrics 缩小);
//   ② 左簇电池/百分比/书签与右侧页码同一条文字行(电池/书签与文本行垂直居中, 迭代12:
//   用户反馈底部对齐导致电池偏低, 改回居中);
//   ③ 中部章节名字号与正文一致(SETTINGS.getReaderFontId(), CJK 经 fallback 解析实际绘制字号),
//   底缘与 UI_12 文本底缘对齐。
// [2026-11-23 用户指令] 电量百分比与 "X/Y" 页码字号 UI_12→UI_10_DIGITS(10pt);
//   百分比文字行框中心线与电池图标中心线严格重合(水平居中), 页码同处该行。
// [2026-11-30 用户指令] ④ 中部章节名固定 14pt: 优先复用常驻 14pt SD 实例(statusBarTitleFontId,
//   纯查表零新增内存), 查不到驻留实例时回退旧"跟正文字号"解析; ⑤ 标题最多显示 9 个字宽
//   (半角算半个), 超出加省略号(capChapterTitleUnits), 之后仍过 truncatedText 兜宽。
void BaseTheme::drawReaderStatusBar(GfxRenderer& renderer, const float bookProgress, const int currentPage,
                                    const int pageCount, std::string chapterTitle, const int textYOffset,
                                    const bool isPageBookmarked, const bool pageCountEstimated,
                                    const float chapterProgress) const {
  auto metrics = UITheme::getInstance().getMetrics();
  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  const auto sb = SETTINGS.statusBarSpec();
  const auto screenHeight = renderer.getScreenHeight();
  const int textY =
      screenHeight - UITheme::getInstance().getStatusBarHeight() - orientedMarginBottom - textYOffset - 4;
  // [2026-11-23 迭代13 用户指令] 左右簇各再让 15px; [迭代16 用户指令] 再各 +6 → 共 21px:
  //   电池离左屏边 21、页码离右屏边 21(在主题水平边距+可视区边距的基础上额外追加,
  //   仅阅读页状态栏, 通用 drawStatusBar 不受影响)。
  const int leftX = metrics.statusBarHorizontalMargin + orientedMarginLeft + 1 + 21;
  const int rightEdgeX =
      renderer.getScreenWidth() - metrics.statusBarHorizontalMargin - orientedMarginRight - 21;

  // 状态栏单行高度基准仍用 UI_12 行高: 仅作为整行高度/章节名底缘基准, 保证正文区不跳动。
  // [2026-11-23] 页码/百分比已改 10pt, 不再以 UI_12 文本底缘为基准, 改为与电池同一中心线。
  const int uiLineH = renderer.getLineHeight(UI_12_FONT_ID);
  const int baseBottom = textY + uiLineH;

  // [2026-11-23 用户指令] 电量百分比与页码用 10pt 子集字体, 与标题栏百分比同一字号。
  const int digitFontId = UI_10_DIGITS_FONT_ID;
  const int digitLineH = renderer.getLineHeight(digitFontId);
  // [迭代15 用户反馈] 垂直居中基准改为中部章节名(正文 14pt)的行框中心: 章节名行高明显大于
  //   小字号数字/电池, 原 UI_12 行框中心让电池/百分比/页码整组显得偏低。章节名底缘仍锚在
  //   baseBottom(状态栏高度不跳动), 其行框中心 = baseBottom - titleLineH/2; 无章节名时回退
  //   UI_12 行框中心(保留 3px 光学校正)。
  constexpr int kReaderBatteryWidth = 28;
  constexpr int kReaderBatteryHeight = 16;
  constexpr int kReaderBatteryCenterNudge = 3;  // 光学校正(仅无章节名回退路径使用)
  // [迭代17 用户反馈] 电池相对 rowCenterY 的独立光学校正: 10pt 数字字形在其行框内偏下
  //   (光学中心低于几何中心), 电池按几何中心对齐后显得偏高, 整体再下移 2px 视觉齐平。
  constexpr int kReaderBatteryOpticalNudge = 2;
  // [迭代21 用户反馈] 电池/百分比/页码整组相对章节名偏高: 14pt 章节名的光学中心比其行框
  //   中心低(字形偏行框下部), 按行框几何居中的小元素就显得高。整组(电池/10pt 数字/书签)
  //   再统一下移 2px; 电池与数字的相对对齐关系不变(两者同 +2)。
  constexpr int kReaderRowCenterOpticalNudge = 2;
  int titleFontId = 0;
  int titleLineH = 0;
  if (!chapterTitle.empty()) {
    // [2026-11-30 用户指令] 章节标题最多显示 9 个字宽(半角算半个), 超出加省略号。
    //   chapterTitle 是按值传入的副本, 原地截断后测量/绘制统一用截断串。
    chapterTitle = capChapterTitleUnits(chapterTitle);
    // [2026-11-30 用户指令] 标题字号固定 14pt、跟当前阅读会话的字体家族(本书覆盖优先):
    //   优先复用【已驻留】的 14pt SD 实例(sdFontSystem.statusBarTitleFontId() 纯查表
    //   绝不新装 —— 阅读会话内 setupUiFallbacks 必然为 UI_12 档登记了钳制到 14pt 的
    //   SD 回退实例, reader 字号恰为 14 时去重直接复用正文全量实例) → 零新增内存。
    //   查不到驻留实例(无 SD 家族 / 家族无 CJK 覆盖 / 家族没有 14pt 文件)时回退旧逻辑
    //   (跟正文字号解析), 行为与改动前一致。
    titleFontId = sdFontSystem.statusBarTitleFontId();
    if (titleFontId == 0) {
      titleFontId = renderer.resolveTextFontId(SETTINGS.getReaderFontId(), chapterTitle.c_str());
    }
    if (titleFontId != 0) {
      titleLineH = renderer.getLineHeight(titleFontId);
    }
  }
  const int rowCenterY = (titleLineH > 0) ? (baseBottom - titleLineH + titleLineH / 2 + kReaderRowCenterOpticalNudge)
                                          : (textY + uiLineH / 2 + kReaderBatteryCenterNudge);
  const int digitTextY = rowCenterY - digitLineH / 2;  // 10pt 文字顶边, 行框中心 = rowCenterY

  // --- 右侧: 页码 X/Y ---
  // [2026-11-23 用户指令] 估算态(索引未完)取消 "~" 前缀, 仅保留尾部 "+"(原 "~N+" → "N+")。
  char progressStr[32] = {0};
  if (pageCountEstimated) {
    snprintf(progressStr, sizeof(progressStr), "%d/%d+", currentPage, pageCount);
  } else {
    snprintf(progressStr, sizeof(progressStr), "%d/%d", currentPage, pageCount);
  }
  const int pageNumWidth = renderer.getTextWidth(digitFontId, progressStr);
  const int pageNumX = rightEdgeX - pageNumWidth;
  renderer.drawText(digitFontId, pageNumX, digitTextY, progressStr);

  // --- 左侧: 电池图标(加大) + 电量百分比 ---
  // [迭代11] 阅读页固定画 28x16 大电池: 原主题 metrics(Lyra 28x12 / Base 15x12)偏小, 用户要求
  //   画大一点。drawBatteryOutline/fillBatteryIcon 全程按传入宽高绘制(四格/闪电自适应), 无需改主题。
  // [2026-11-23] 电池以 rowCenterY 为基准并叠加 kReaderBatteryOpticalNudge 下移校正,
  //   与 10pt 百分比数字的光学中心齐平(见上方常量注释)。
  int leftCursor = leftX;
  const int batteryY = rowCenterY - kReaderBatteryHeight / 2 + kReaderBatteryOpticalNudge;
  const Rect batteryRect{leftX, batteryY, kReaderBatteryWidth, kReaderBatteryHeight};
  drawBatteryOutline(renderer, batteryRect.x, batteryRect.y, batteryRect.width, batteryRect.height);
  fillBatteryIcon(renderer, batteryRect, powerManager.getBatteryPercentage());
  leftCursor += batteryRect.width + batteryPercentSpacing;
  const std::string percentText = std::to_string(powerManager.getBatteryPercentage()) + "%";
  renderer.drawText(digitFontId, leftCursor, digitTextY, percentText.c_str());
  leftCursor += renderer.getTextWidth(digitFontId, percentText.c_str()) + batteryPercentSpacing;
  // 书签角标保留在左簇末尾(原功能不丢), 与文字行垂直居中
  if (isPageBookmarked) {
    drawBookmarkStatusIcon(renderer, leftCursor, rowCenterY - bookmarkStatusIconHeight / 2);
    leftCursor += bookmarkStatusIconWidth + bookmarkStatusIconGap;
  }

  // --- 中部: 章节名(字号与正文一致), 省略号截断且绝不越过右侧页码 ---
  // [迭代11] 字体改用 SETTINGS.getReaderFontId()(正文字号, 当前 14pt); CJK 经 resolveTextFontId
  //   解析实际可绘制字号。顶部 y = baseBottom - 行高 → 底缘对齐基准线(字体/行高已在上方解析,
  //   供整条状态栏的垂直居中基准使用)。
  if (titleFontId != 0) {
    const int titleY = baseBottom - titleLineH;
    constexpr int kZoneGap = 12;  // 与左右簇的最小间隙
    const int zoneLeft = leftCursor + kZoneGap;
    const int zoneWidth = pageNumX - kZoneGap - zoneLeft;
    if (zoneWidth > 0) {
      const auto truncated = renderer.truncatedText(titleFontId, chapterTitle.c_str(), zoneWidth);
      const int titleWidth = renderer.getTextWidth(titleFontId, truncated.c_str());
      const int titleX = zoneLeft + std::max(0, (zoneWidth - titleWidth) / 2);
      renderer.drawText(titleFontId, titleX, titleY, truncated.c_str());
    }
  }

  // --- 进度条(若启用): 几何与原 drawStatusBar fillMargin=true 分支一致, 铺满屏宽 ---
  if (sb.showsProgressBar()) {
    const int progressBarMaxWidth = renderer.getScreenWidth();
    const int progressBarY = renderer.getScreenHeight() - orientedMarginBottom - sb.progressBarHeightPx + 1;
    size_t progress;
    if (sb.progressBarMode == CrossPointSettings::STATUS_BAR_PROGRESS_BAR::BOOK_PROGRESS) {
      progress = static_cast<size_t>(bookProgress);
    } else if (chapterProgress >= 0.0f) {
      progress = static_cast<size_t>(chapterProgress * 100.0f);
    } else {
      progress = (pageCount > 0) ? (static_cast<float>(currentPage) / pageCount) * 100 : 0;
    }
    const int barWidth = progressBarMaxWidth * progress / 100;
    const int barHeight = sb.progressBarHeightPx + (orientedMarginBottom - 1);
    renderer.fillRect(0, progressBarY, barWidth, barHeight, true);
  }
}

void BaseTheme::drawHelpText(const GfxRenderer& renderer, Rect rect, const char* label) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  auto truncatedLabel =
      renderer.truncatedText(UI_12_FONT_ID, label, rect.width - metrics.contentSidePadding * 2, EpdFontFamily::REGULAR);
  renderer.drawCenteredText(UI_12_FONT_ID, rect.y, truncatedLabel.c_str());
}

void BaseTheme::drawTextField(const GfxRenderer& renderer, Rect rect, const int textWidth, bool cursorMode,
                              int contentStartX, int contentWidth) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int lineHeight = renderer.getLineHeight(UI_12_FONT_ID);
  const int lineY = rect.y + rect.height + lineHeight + metrics.verticalSpacing;
  const int thickness = cursorMode ? metrics.textFieldCursorThickness : metrics.textFieldNormalThickness;
  if (contentWidth > 0) {
    renderer.drawLine(rect.x + contentStartX, lineY,
                      rect.x + contentStartX + contentWidth + metrics.textFieldLineEndOffset, lineY, thickness, true);
  } else {
    const int lineW = textWidth + metrics.textFieldHorizontalPadding * 2;
    const int lineStart = rect.x + (rect.width - lineW) / 2;
    renderer.drawLine(lineStart, lineY, lineStart + lineW + metrics.textFieldLineEndOffset, lineY, thickness, true);
  }
}

void BaseTheme::drawOptionPopup(const GfxRenderer& renderer, const char* title, const std::vector<std::string>& options,
                                int selectedIndex) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  // [2026-11-11 用户指令] 选项字号 UI_12→NOTOSANS_14("改大一号", 与 CJK fallback 14pt 对齐),
  //   与 OptionPopup::getLayout 命中区同值。
  const int optionFontId = NOTOSANS_14_FONT_ID;
  const EpdFontFamily::Style optionStyle =
      metrics.optionPopupOptionFontBold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;

  const int itemSpacing = metrics.optionPopupItemSpacing;
  const int innerPadding = metrics.optionPopupInnerPadding;
  const int selectionHPadding = metrics.optionPopupSelectionHPadding;
  const int selectionVPadding =
      metrics.optionPopupSelectionVPadding + kOptionPopupSelectionVPaddingExtra;  // [2026-11-11] 上下 +10

  const int baseOptionLineHeight = renderer.getLineHeight(optionFontId);
  // [2026-11-11 v2 用户指令] 标题字号 UI_12→NOTOSANS_14("信息内容的空间大一点"), 与多行版
  //   drawOptionPopup/OptionPopup::getLayout 同口径; 行高取 CJK fallback 后实际行高最大值。
  int titleLineHeight = renderer.getLineHeight(NOTOSANS_14_FONT_ID);
  {
    const int rid = renderer.resolveTextFontId(NOTOSANS_14_FONT_ID, title, EpdFontFamily::BOLD);
    titleLineHeight = std::max(titleLineHeight, renderer.getLineHeight(rid));
  }

  // [2026-09-18 fix] CJK 选项经 fallbackFontMap_ 改走 14pt 字体, 其 advanceY 大于拉丁选项字号;
  //   若仍用拉丁行高算行高/居中, 中文选项文字会偏下且可能上下裁切。取"实际绘制字号"的最大行高
  //   (拉丁=原字号行高, 中文=14pt 行高) 作为统一行高, 保证中文选项在选中框内居中且完整。
  int maxResolvedLineH = baseOptionLineHeight;
  for (const auto& opt : options) {
    const int rid = renderer.resolveTextFontId(optionFontId, opt.c_str(), optionStyle);
    maxResolvedLineH = std::max(maxResolvedLineH, renderer.getLineHeight(rid));
  }
  const int rowHeight = maxResolvedLineH + selectionVPadding * 2;

  int maxTextWidth = renderer.getTextWidth(NOTOSANS_14_FONT_ID, title, EpdFontFamily::BOLD);
  for (const auto& opt : options) {
    int w = renderer.getTextWidth(optionFontId, opt.c_str(), optionStyle);
    if (w > maxTextWidth) maxTextWidth = w;
  }

  const int optionCount = static_cast<int>(options.size());
  const int listHeight = rowHeight * optionCount + itemSpacing * (optionCount - 1);
  const int dialogW = std::min((maxTextWidth + innerPadding * 2 + selectionHPadding * 2) * 12 / 10,
                               pageWidth - (metrics.optionPopupDialogSideMargin + kOptionPopupSideMarginExtra) * 2);
  const int contentHeight = titleLineHeight + metrics.optionPopupTitleGap + kOptionPopupTitleGapExtra + listHeight;
  const int dialogH = contentHeight + innerPadding * 2;
  const int dialogX = (pageWidth - dialogW) / 2;
  const int dialogY = (pageHeight - dialogH) / 2;

  const int frameThickness = metrics.popupFrameThickness;
  const int frameRadius = metrics.popupCornerRadius;

  if (frameRadius > 0) {
    renderer.fillRoundedRect(dialogX - frameThickness, dialogY - frameThickness, dialogW + frameThickness * 2,
                             dialogH + frameThickness * 2, frameRadius + frameThickness, Color::White);
    renderer.fillRoundedRect(dialogX, dialogY, dialogW, dialogH, frameRadius, Color::Black);
    renderer.fillRoundedRect(dialogX + frameThickness, dialogY + frameThickness, dialogW - frameThickness * 2,
                             dialogH - frameThickness * 2,
                             frameRadius - frameThickness > 0 ? frameRadius - frameThickness : 0, Color::White);
  } else {
    renderer.fillRect(dialogX - frameThickness, dialogY - frameThickness, dialogW + frameThickness * 2,
                      dialogH + frameThickness * 2, true);
    renderer.fillRect(dialogX, dialogY, dialogW, dialogH, false);
  }

  int y = dialogY + innerPadding;

  renderer.drawCenteredText(NOTOSANS_14_FONT_ID, y, title, true, EpdFontFamily::BOLD);
  y += titleLineHeight;

  if (metrics.optionPopupTitleSeparator) {
    const int sepY = y + metrics.optionPopupTitleGap / 2;
    renderer.drawLine(dialogX + innerPadding, sepY, dialogX + dialogW - innerPadding, sepY, true);
  }

  y += metrics.optionPopupTitleGap + kOptionPopupTitleGapExtra;  // [2026-11-11] 选项区与标题间距 +10

  const int itemRectX = dialogX + innerPadding;
  const int itemRectW = dialogW - innerPadding * 2;
  const int selectionRadius = metrics.optionPopupSelectionRadius;

  for (int i = 0; i < optionCount; i++) {
    const int itemY = y + i * (rowHeight + itemSpacing);
    const bool selected = (i == selectedIndex);
    const char* labelText = options[i].c_str();

    if (metrics.optionPopupDrawAllRows || selected) {
      Color rowColor;
      if (selected) {
        rowColor = metrics.optionPopupSelectionLight ? Color::LightGray : Color::Black;
      } else {
        rowColor = Color::White;
      }
      if (selectionRadius > 0) {
        renderer.fillRoundedRect(itemRectX, itemY, itemRectW, rowHeight, selectionRadius, rowColor);
      } else {
        renderer.fillRect(itemRectX, itemY, itemRectW, rowHeight, rowColor == Color::Black);
      }
    }

    // [2026-09-18 fix] 用"实际绘制字号"的行高居中: CJK 串回退到 14pt 字体后行高更大,
    //   用拉丁行高居中会把中文文字压到选中框下半部。这里取回退后的 resolvedId 行高做居中。
    const int resolvedFontId = renderer.resolveTextFontId(optionFontId, labelText, optionStyle);
    const int resolvedLineH = renderer.getLineHeight(resolvedFontId);
    const int textW = renderer.getTextWidth(optionFontId, labelText, optionStyle);
    const int textY = itemY + (rowHeight - resolvedLineH) / 2;
    const int textX = itemRectX + (itemRectW - textW) / 2;
    // Unselected items: text is dark (invert=true means draw on white bg).
    // Selected on dark bg: text must be white (invert=false).
    // Selected on light bg: text stays dark (invert=true).
    const bool invertText = selected ? metrics.optionPopupSelectionLight : true;
    renderer.drawText(optionFontId, textX, textY, labelText, invertText, optionStyle);
  }
}

void BaseTheme::drawOptionPopup(const GfxRenderer& renderer, const std::vector<std::string>& titleLines,
                               const std::vector<std::string>& options, int selectedIndex, bool dimBackdrop,
                               int sideMargin) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  // [2026-11-11 用户指令] 选项字号 UI_12→NOTOSANS_14("改大一号", 与 CJK fallback 14pt 对齐),
  //   与 OptionPopup::getLayout 命中区同值。
  const int optionFontId = NOTOSANS_14_FONT_ID;
  const EpdFontFamily::Style optionStyle =
      metrics.optionPopupOptionFontBold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;

  const int itemSpacing = metrics.optionPopupItemSpacing;
  const int innerPadding = metrics.optionPopupInnerPadding;
  const int selectionHPadding = metrics.optionPopupSelectionHPadding;
  const int selectionVPadding =
      metrics.optionPopupSelectionVPadding + kOptionPopupSelectionVPaddingExtra;  // [2026-11-11] 上下 +10
  // [2026-11-11 用户指令] 弹框左右边距 +20(常量定义见 BaseTheme.h kOptionPopupSideMarginExtra),
  //   与 OptionPopup::getLayout 命中区计算保持同一取值, 绘制与触摸命中永不漂移。
  const int margin = (sideMargin >= 0 ? sideMargin : metrics.optionPopupDialogSideMargin) +
                     kOptionPopupSideMarginExtra;

  const int baseOptionLineHeight = renderer.getLineHeight(optionFontId);
  // [2026-11-11 v2 用户指令] 标题字号 UI_12→NOTOSANS_14("信息内容的空间大一点"): 标题是弹框的
  //   主要信息, 选项行已压缩(见 kOptionPopupSelectionVPaddingExtra=0), 标题相应升为 14pt 粗体。
  //   行高取"实际绘制字号"(CJK 标题经 fallbackFontMap_ 回退 14pt CJK 后行高更大)的最大值,
  //   防止中文标题被行高裁切(与下方选项行高的 2026-09-18 fix 同口径)。
  int titleLineHeight = renderer.getLineHeight(NOTOSANS_14_FONT_ID);
  for (const auto& l : titleLines) {
    const int rid = renderer.resolveTextFontId(NOTOSANS_14_FONT_ID, l.c_str(), EpdFontFamily::BOLD);
    titleLineHeight = std::max(titleLineHeight, renderer.getLineHeight(rid));
  }
  // [2026-09-18 fix] CJK 选项经 fallbackFontMap_ 改走 14pt 字体, 其 advanceY 大于拉丁选项字号;
  //   若仍用拉丁行高算行高/居中, 中文选项文字会偏下且可能上下裁切。取"实际绘制字号"的最大行高
  //   (拉丁=原字号行高, 中文=14pt 行高) 作为统一行高, 保证中文选项在选中框内居中且完整。
  int maxResolvedLineH = baseOptionLineHeight;
  for (const auto& opt : options) {
    const int rid = renderer.resolveTextFontId(optionFontId, opt.c_str(), optionStyle);
    maxResolvedLineH = std::max(maxResolvedLineH, renderer.getLineHeight(rid));
  }
  const int rowHeight = maxResolvedLineH + selectionVPadding * 2;

  // 对话框宽度由"最长标题行 or 最长选项"决定(标题测量同步 NOTOSANS_14)
  int maxTextWidth = 0;
  for (const auto& l : titleLines) {
    const int w = renderer.getTextWidth(NOTOSANS_14_FONT_ID, l.c_str(), EpdFontFamily::BOLD);
    if (w > maxTextWidth) maxTextWidth = w;
  }
  for (const auto& opt : options) {
    const int w = renderer.getTextWidth(optionFontId, opt.c_str(), optionStyle);
    if (w > maxTextWidth) maxTextWidth = w;
  }

  const int optionCount = static_cast<int>(options.size());
  const int listHeight = rowHeight * optionCount + itemSpacing * (optionCount - 1);
  const int titleBlockH = static_cast<int>(titleLines.size()) * titleLineHeight;
  const int contentHeight = titleBlockH + metrics.optionPopupTitleGap + kOptionPopupTitleGapExtra + listHeight;
  const int dialogW = std::min((maxTextWidth + innerPadding * 2 + selectionHPadding * 2) * 12 / 10,
                               pageWidth - margin * 2);
  const int dialogH = contentHeight + innerPadding * 2;
  const int dialogX = (pageWidth - dialogW) / 2;
  const int dialogY = (pageHeight - dialogH) / 2;

  const int frameThickness = metrics.popupFrameThickness;
  const int frameRadius = metrics.popupCornerRadius;

  // 可选整屏遮罩: 用 LightGray 点画盖住底层画面(模态场景)
  if (dimBackdrop) {
    renderer.fillRectDither(0, 0, pageWidth, pageHeight, Color::LightGray);
  }

  if (frameRadius > 0) {
    renderer.fillRoundedRect(dialogX - frameThickness, dialogY - frameThickness, dialogW + frameThickness * 2,
                             dialogH + frameThickness * 2, frameRadius + frameThickness, Color::White);
    renderer.fillRoundedRect(dialogX, dialogY, dialogW, dialogH, frameRadius, Color::Black);
    renderer.fillRoundedRect(dialogX + frameThickness, dialogY + frameThickness, dialogW - frameThickness * 2,
                             dialogH - frameThickness * 2,
                             frameRadius - frameThickness > 0 ? frameRadius - frameThickness : 0, Color::White);
  } else {
    renderer.fillRect(dialogX - frameThickness, dialogY - frameThickness, dialogW + frameThickness * 2,
                     dialogH + frameThickness * 2, true);
    renderer.fillRect(dialogX, dialogY, dialogW, dialogH, false);
  }

  int y = dialogY + innerPadding;
  // 多行标题: 逐行居中绘制(每行均不超出对话框宽度); 字号 NOTOSANS_14 粗体(与布局测量同值)。
  for (const auto& l : titleLines) {
    renderer.drawCenteredText(NOTOSANS_14_FONT_ID, y, l.c_str(), true, EpdFontFamily::BOLD);
    y += titleLineHeight;
  }

  if (metrics.optionPopupTitleSeparator) {
    const int sepY = y + metrics.optionPopupTitleGap / 2;
    renderer.drawLine(dialogX + innerPadding, sepY, dialogX + dialogW - innerPadding, sepY, true);
  }

  y += metrics.optionPopupTitleGap + kOptionPopupTitleGapExtra;  // [2026-11-11] 选项区与标题间距 +10

  const int itemRectX = dialogX + innerPadding;
  const int itemRectW = dialogW - innerPadding * 2;
  const int selectionRadius = metrics.optionPopupSelectionRadius;

  for (int i = 0; i < optionCount; i++) {
    const int itemY = y + i * (rowHeight + itemSpacing);
    const bool selected = (i == selectedIndex);
    const char* labelText = options[i].c_str();

    if (metrics.optionPopupDrawAllRows || selected) {
      Color rowColor;
      if (selected) {
        rowColor = metrics.optionPopupSelectionLight ? Color::LightGray : Color::Black;
      } else {
        rowColor = Color::White;
      }
      if (selectionRadius > 0) {
        renderer.fillRoundedRect(itemRectX, itemY, itemRectW, rowHeight, selectionRadius, rowColor);
      } else {
        renderer.fillRect(itemRectX, itemY, itemRectW, rowHeight, rowColor == Color::Black);
      }
    }

    // [2026-09-18 fix] 用"实际绘制字号"的行高居中: CJK 串回退到 14pt 字体后行高更大,
    //   用拉丁行高居中会把中文文字压到选中框下半部。这里取回退后的 resolvedId 行高做居中。
    const int resolvedFontId = renderer.resolveTextFontId(optionFontId, labelText, optionStyle);
    const int resolvedLineH = renderer.getLineHeight(resolvedFontId);
    const int textW = renderer.getTextWidth(optionFontId, labelText, optionStyle);
    const int textY = itemY + (rowHeight - resolvedLineH) / 2;
    const int textX = itemRectX + (itemRectW - textW) / 2;
    const bool invertText = selected ? metrics.optionPopupSelectionLight : true;
    renderer.drawText(optionFontId, textX, textY, labelText, invertText, optionStyle);
  }
}

Rect BaseTheme::homeMenuCellRect(Rect /*gridRect*/, int /*index*/, int /*count*/) const {
  // 默认实现(Classic 主题不使用网格菜单): 返回空矩形。
  // 网格布局由 LyraTheme 覆盖实现。
  return Rect{0, 0, 0, 0};
}

int BaseTheme::homeMenuCellAtPoint(Rect /*gridRect*/, int /*count*/, int /*px*/, int /*py*/) const {
  // 默认实现: 不支持点命中, 返回 -1。
  return -1;
}
