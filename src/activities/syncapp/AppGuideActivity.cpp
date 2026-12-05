#include "AppGuideActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>  // tr(STR_BACK) 用于底部"« Back"提示

#include <algorithm>

#include "components/UITheme.h"
#include "fontIds.h"
#include "util/QrUtils.h"

// ===========================================================================
// AppGuideActivity — 实现
// ===========================================================================

// 构造: 透传基类 + 缓存 4 个内容字段。Q rUtils 实际在 render() 里跑, 这里只持有 std::string。
AppGuideActivity::AppGuideActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                   std::string headerTitle, std::string stepOne, std::string stepTwo,
                                   std::string qrPayload)
    : Activity("AppGuide", renderer, mappedInput),
      headerTitle_(std::move(headerTitle)),
      stepOne_(std::move(stepOne)),
      stepTwo_(std::move(stepTwo)),
      qrPayload_(std::move(qrPayload)) {}

void AppGuideActivity::onEnter() {
  Activity::onEnter();
  requestUpdate();
}

void AppGuideActivity::onExit() {
  // 本页无后台 worker / 网络操作 / 文件句柄, 只在 render() 调 QrUtils::drawQrCode(纯绘制)。
  // 直接调基类即可。
  Activity::onExit();
}

// ===========================================================================
// 输入循环: Back 即退出回 SyncApp
// ===========================================================================
void AppGuideActivity::loop() {
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    finish();
    return;
  }
}

// ===========================================================================
// 渲染: 标题栏 + 步骤(10pt 居中, 编号)+ QR code + 底部 Back hint
// ===========================================================================
void AppGuideActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const int centerX = pageWidth / 2;
  const auto& theme = UITheme::getInstance();
  const auto metrics = theme.getMetrics();

  // ── 标题栏(参考 SettingsActivity / SystemUpdateActivity / VRCodeActivity / OtherTransferActivity:
  //   GUI.drawHeader 画"标题 + 底部分隔线"; 版本号仅在设置界面显示, 此处副标题置空) ──
  // 作用: drawHeader(renderer, Rect{x=top, y=metrics.topPadding, w=pageWidth, h=metrics.headerHeight},
  //                  标题字符串, 副标题字符串=nullptr) —— 见 LyraTheme.h:93。
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                 headerTitle_.c_str(), nullptr);

  // ── 步骤区(标题栏下方, 10pt, 带"1." "2."编号) ────────────────────────────
  //   步骤 1/2 是单行/2 行的短文本, 用 wrapText 按词换行;
  //   整块以 centerX 居中, 但块内各行统一左对齐(见下方绘制循环)。
  const int stepFont = UI_12_FONT_ID;
  const int stepLineH = renderer.getLineHeight(stepFont);
  const int maxW = pageWidth - 2 * (metrics.contentSidePadding + 8);

  // 标题栏下方起步 + 一段间距, 不与标题栏底部/分隔线撞(沿用 SystemUpdateActivity 的 statusY 公式)
  int cursorY = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;

  const std::vector<std::string> stepOneWrapped = wrapText(stepOne_, maxW, stepFont);
  const std::vector<std::string> stepTwoWrapped = wrapText(stepTwo_, maxW, stepFont);

  // 拼装"步骤文本"(每条 prepend "1. "/"2. ", 与 VRCodeActivity 的 Notes 列表一致风格)
  // 用 push_back 而不是 init_list, 避开单元素 brace-init 与隐式 std::initializer_list 转换的歧义。
  std::vector<std::string> blocks;
  blocks.push_back(std::string("1. ") + (stepOneWrapped.empty() ? std::string() : stepOneWrapped.front()));
  if (stepOneWrapped.size() > 1) {
    for (size_t i = 1; i < stepOneWrapped.size(); ++i) blocks.push_back(std::string("   ") + stepOneWrapped[i]);
  }
  blocks.push_back(std::string("2. ") + (stepTwoWrapped.empty() ? std::string() : stepTwoWrapped.front()));
  if (stepTwoWrapped.size() > 1) {
    for (size_t i = 1; i < stepTwoWrapped.size(); ++i) blocks.push_back(std::string("   ") + stepTwoWrapped[i]);
  }

  // ── 逐行绘制步骤 ──────────────────────────────────────────────────────────
  //   [2026-09-11] 由"逐行各自居中"改为"块内统一左对齐":
  //     原先每行单独居中(x = centerX - w/2), 而各行宽度不同 —— 编号行"1. ..."与"2. ..."
  //     宽度差多少、左边缘就差多少, 视觉上"2."相对"1."明显右移。现改为:
  //     ① 取块内最长行决定左边缘 linesLeftX = centerX - maxLineW/2, 所有行都从 linesLeftX
  //        起绘 → 编号左边缘严格对齐; 整块仍以 centerX 为对称轴(与下方居中二维码、标题栏一致)。
  //     ② 续行在 blocks 里已带 "   " 三空格前缀, 左对齐后自然形成悬挂缩进, 与编号后的正文对齐。
  int maxLineW = 0;
  for (const auto& ln : blocks) {
    maxLineW = std::max(maxLineW, renderer.getTextWidth(stepFont, ln.c_str(), EpdFontFamily::REGULAR));
  }
  const int linesLeftX = centerX - maxLineW / 2;

  //   [2026-09-11] 步骤 1 与步骤 2 之间额外加 10px: 原统一行距(stepLineH + 4)下两条步骤挨得太近,
  //   缺少分组感(用户截图反馈)。
  constexpr int kStepBlockGap = 10;
  // blocks 中"2. "行的下标: "1." 行占 1 条 + 步骤 1 的续行(stepOneWrapped.size() - 1)条;
  // wrapText 至少返回 1 行(空串时返回 {""}), 故该下标 ≥ 1, 不会误加到首行。
  const size_t stepTwoStartIdx = stepOneWrapped.size();

  for (size_t idx = 0; idx < blocks.size(); ++idx) {
    if (idx == stepTwoStartIdx) cursorY += kStepBlockGap;  // 步骤间额外间距, 只加在"2."行之前
    renderer.drawText(stepFont, linesLeftX, cursorY, blocks[idx].c_str(), true, EpdFontFamily::REGULAR);
    cursorY += stepLineH + 4;
  }

  // ── 二维码区: 占步骤与底部 ButtonHint 之间所有剩余空间, 居中正方形 ──
  const int hintsTop = pageHeight - metrics.buttonHintsHeight;  // 768 - 40 = 728(竖屏 Portrait)
  const int qrMarginTop = 24;                                   // 步骤与 QR 之间再留一块间距
  const int qrMarginBottom = 12;                                // 留 12px 避免压到 ButtonHint
  const int qrAreaTop = cursorY + qrMarginTop;
  const int qrAreaHeight = hintsTop - qrAreaTop - qrMarginBottom;
  const int contentWidth = pageWidth - 2 * metrics.contentSidePadding;
  // 三者取最小做边长: 内容宽(左右不越界)、剩余高(上下不越界)、上限 360(跟随 VRCodeActivity 的 kQrMaxSide)。
  constexpr int kQrMaxSide = 360;
  const int qrSide = std::min({contentWidth, qrAreaHeight, kQrMaxSide});

  if (qrSide > 0 && !qrPayload_.empty()) {
    // 居中: 水平按 pageWidth 居中, 垂直按 qrArea 居中
    const Rect qrBounds((pageWidth - qrSide) / 2, qrAreaTop + (qrAreaHeight - qrSide) / 2, qrSide, qrSide);
    // 作用: drawQrCode(renderer, bounds, payload) —— 见 QrUtils.cpp:11。payload 是字符串,
    //       QR 容量随长度自动选 version(ECC_LOW), 上限 ~2953 字节。
    QrUtils::drawQrCode(renderer, qrBounds, qrPayload_);
  }

  // ── 底部按钮提示: 仅返回(Confirm 留空) ─────────────────────────────────
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}

// ===========================================================================
// 渲染辅助
// ===========================================================================

// 【作用】按词换行(超长单词硬断), 适配 maxW 居中显示。算法与 OtherTransferActivity /
//         SystemUpdateActivity 同步, 为避免文件级互相依赖, 保留本地副本。
// 【入参】text —— 原文; maxW —— 最大像素宽; fontId —— 字体 id(决定字符宽)。
// 【返回值】std::vector<std::string> —— 逐行文本。
std::vector<std::string> AppGuideActivity::wrapText(const std::string& text, int maxW, int fontId) const {
  std::vector<std::string> lines;
  std::string cur;
  size_t i = 0;
  const size_t n = text.size();
  while (i < n) {
    // 跳过空白
    while (i < n && (text[i] == ' ' || text[i] == '\n' || text[i] == '\t')) ++i;
    if (i >= n) break;
    // 取一个词
    size_t j = i;
    while (j < n && text[j] != ' ' && text[j] != '\n' && text[j] != '\t') ++j;
    std::string word = text.substr(i, j - i);
    i = j;

    // 单词本身超过行宽 → 硬断成多块
    if (renderer.getTextWidth(fontId, word.c_str(), EpdFontFamily::REGULAR) > maxW) {
      if (!cur.empty()) {
        lines.push_back(cur);
        cur.clear();
      }
      std::string chunk;
      for (char c : word) {
        std::string test = chunk + c;
        if (renderer.getTextWidth(fontId, test.c_str(), EpdFontFamily::REGULAR) > maxW && !chunk.empty()) {
          lines.push_back(chunk);
          chunk.clear();
        }
        chunk += c;
      }
      cur = chunk;  // 余下部分作为下一行起点
      continue;
    }

    // 普通词: 试着接上行
    std::string test = cur.empty() ? word : cur + " " + word;
    if (renderer.getTextWidth(fontId, test.c_str(), EpdFontFamily::REGULAR) > maxW) {
      lines.push_back(cur);
      cur = word;
    } else {
      cur = test;
    }
  }
  if (!cur.empty()) lines.push_back(cur);
  if (lines.empty()) lines.push_back("");
  return lines;
}
