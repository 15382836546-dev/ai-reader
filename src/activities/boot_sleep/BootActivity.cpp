#include "BootActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>

#include "fontIds.h"
#include "images/Logo120.h"

// 【Logo 放大方案 2026-08-22】用户要求开机 logo 比之前大一点。Logo120.h 是固定尺寸的 1-bpp
//       位图(120×120, MSB-first, bit==0=黑墨, 90° CCW 预编码), GfxRenderer::drawImage 是
//       display.drawImage 的字节级 blit 透传, 不做任何缩放 —— 直接 `drawImage(Logo120, x, y, 200, 200)`
//       会按 200 字节/行 stride 读 Logo120 的 120 行, 越界处的帧缓冲残留/未初始化导致乱码和越界刷屏。
// 解决方案: 在本文件内仿 GfxRenderer::drawIcon 的逐像素路径写一个最近邻缩放 helper, 把
//       Logo120 的 120 字节映射到任意 dstSize×dstSize 区域(本批次选 192, 比 120 大 60%)。
//       方向映射与现有 LyraTheme::drawIconScaledTo / drawIcon 完全一致:
//         源(row, col) -> 屏(dstXBase + (size-1-row) * dstSize/size, dstYBase + col * dstSize/size)
//       这里 size=Logo120 真实边长 120(与位图 byte 一一对应), dstSize=屏上目标边长 192。
// BootActivity 进入时强制 Portrait, 见 onEnter() 内 setOrientation(...), 方向与上述映射一致;
//       drawIconScaledTo 内核 (srcSize-1-row, col) 这个方向变换已经测过正面朝上, 直接复用。
namespace {
// 【作用】把 srcSize×srcSize 的 1bpp MSB-first 方形位图(bit0=有墨)按最近邻缩放绘制到屏上
//       dstSize×dstSize 区域, 应用于 Logo120 这种预旋转位图。逐像素路径与 drawImage 字节
//       blit 路径不同, 支持任意目标尺寸。
//       【方向映射】与 GfxRenderer::drawIcon / drawIconScaled 完全一致: 源(row,col) -> 屏(srcSize-1-row, col)。
//         即源"行"映射到屏"横向"(倒序)、源"列"映射到屏"纵向"(正序), 等价于 90° CCW 预编码方阵的正立显示。
//       【实心填充·关键修复 2026-08-24】旧实现"按源像素逐点画 1 个目标像素": 当 dstSize>srcSize(放大)时,
//         相邻目标像素步长 192/120=1.6, 整数除会漏掉约每 3 个里的 1 个像素, 导致 logo 笔画稀疏、整体发灰/不够黑。
//         本版本改为"遍历目标每个像素、反查其对应源像素"的标准最近邻上采样, 每个目标像素都被正确落墨,
//         放大后 logo 是实心填充, 黑色饱和、笔画连贯。
// 【入参】renderer=绘制目标; bitmap=源位图; x/y=缩放后图标左上角屏幕坐标;
//        srcSize=源位图边长(如 120); dstSize=屏上目标边长(如 192)。
// 【返回值】无。
void drawLogoScaled(const GfxRenderer& renderer, const uint8_t bitmap[], const int x, const int y,
                    const int srcSize, const int dstSize) {
  if (bitmap == nullptr || srcSize <= 0 || dstSize <= 0) return;
  const int srcRowBytes = (srcSize + 7) / 8;
  // 遍历【目标】每个像素(保证放大实心), 反查源像素:
  //   dstX -> 源 row = (srcSize-1) - dstX*srcSize/dstSize  (与正向 (srcSize-1-row) 反函数一致)
  //   dstY -> 源 col = dstY*srcSize/dstSize                (与正向 col 反函数一致)
  for (int dstY = 0; dstY < dstSize; ++dstY) {
    const int col = dstY * srcSize / dstSize;
    for (int dstX = 0; dstX < dstSize; ++dstX) {
      const int row = srcSize - 1 - dstX * srcSize / dstSize;
      const uint8_t byte = bitmap[row * srcRowBytes + (col >> 3)];
      const bool ink = ((byte >> (7 - (col & 7))) & 1) == 0;  // 位 0 = 有墨
      if (!ink) continue;
      renderer.drawPixel(x + dstX, y + dstY, true);
    }
  }
}
// [2026-08-22] 把开机画面的 Logo 放大到 192(原 120, 提升 60%), 居中后上下距 ~= 180, 仍有 ~360 空间放文字。
constexpr int kBootLogoSize = 152;
}  // namespace

void BootActivity::onEnter() {
  Activity::onEnter();

  // [2026-10-16] 不再强制 Portrait: 开机画面跟随系统 Read Ori(SETTINGS.orientation, 由 setup() 经
  //   ReaderUtils::applyOrientation 设定)。Logo120 走 drawLogoScaled(逐像素 drawPixel, 方向感知),
  //   故 Read Ori=Portrait 180 时开机 Logo 与副标题会整体 180° 翻转, 与关机画面行为一致。
  //   下游活动各自按自身需求 setOrientation, 不会被"污染"(原注释担忧的 552 宽越界属旧面板尺寸, 现已为 480 逻辑宽)。

  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  renderer.clearScreen();
  // [2026-08-22] Logo120 现在通过 drawLogoScaled 逐像素放大到 192px 居中绘制。
  //       原 drawImage(Logo120, x, y, 120, 120) 是字节级 blit, 不支持任意缩放(读越界会乱码)。
  //       drawLogoScaled 替代: 保持 Logo120.h 不动(位图不重生成), 屏上输出尺寸 = kBootLogoSize。
  const int logoX = (pageWidth - kBootLogoSize) / 2;
  const int logoY = (pageHeight - kBootLogoSize) / 2;
  drawLogoScaled(renderer, Logo120, logoX, logoY, /*srcSize=*/120, /*dstSize=*/kBootLogoSize);

  // [2026-08-22] "AI-Reader" 副标题字号: 原 SMALL(8pt)在 192px Logo 之下显得过小, 升档后
  //       视觉权重与 Logo 匹配且保留 "副标题" 弱于 Logo 的层级。8/10pt 两档已移除, 现统一用 NOTOSERIF_14(14pt)。
  renderer.drawCenteredText(NOTOSERIF_14_FONT_ID, pageHeight / 2 + 80, "AI-Reader");
  // [2026-09-28] 版本号仅在设置界面显示, 开机画面不再绘制(与 BootLockActivity / SleepActivity 一致)。
  renderer.displayBuffer();
}
