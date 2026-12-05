#include "EpubReaderBookmarksActivity.h"

#include <GfxRenderer.h>
#include <HalDisplay.h>  // 全局 display: onEnter/onExit 设置白刷周期(setWhiteFlashPeriod)
#include <I18n.h>

#include <algorithm>
#include <string>
#include <vector>

#include "../../util/BookmarkFile.h"
#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {
constexpr int ENTER_DELETE_MODE_MS = 700;

// Layout constants used in renderScreen
constexpr int LINE_HEIGHT = 60;
// [2026-11-07 参考 TXT 书签页] 书签标题/百分比文字在行内的上下边距增量(单侧, 行高共 +30):
//   drawList 内部文字垂直居中(textY = itemY + (rowH-lineH)/2), 行高加 30 → 文字下移 15 且上下各多 15px。
//   通过给 drawList 传 rowHeightOverride = getListRowStep(false) + LIST_TEXT_PAD_VERT*2 实现。
constexpr int LIST_TEXT_PAD_VERT = 15;  // 行内文字上下边距增量(单侧, 行高共 +30)
// [2026-11-07 用户指令] 书签标题单行显示, 最多 15 个字(超出的才补 "...")。
//   [2026-11-07 实机截图根因] 之前按"字符数"切两行, 但 EPUB 章节正文里混有【不可见空白】
//   (U+3000 全角空格 / U+00A0 不换行空格, 中文书籍正文缩进常见), 这些字符【占字符额度但不显示】,
//   于是第一行只有 5~6 个可见字 + 右侧大片空白(实测: "9.8.1" 与 "归" 之间空了 48px)。
//   对策: ① 标题先做空白规范化(所有 Unicode 空白折叠成 1 个 ASCII 空格);
//        ② 额度按【可见字符】计(空白不占额度); ③ 恢复单行(行高 70, 每页 9 行),
//          让标题把整行宽度填满, 不再出现"半行文字 + 半行空白"。
constexpr size_t kBookmarkTitleMaxChars = 15;  // 标题可见字数上限(超过才补 "...")

// 【作用】解码 UTF-8 字符串中的下一个字符。
// 【入参】s —— 源串; pos —— 当前字节位置(输入/输出: 推进到下一个字符)。
// 【返回值】解码出的 Unicode 码点; 遇到非法/截断序列时按 1 字节推进并返回该字节值。
uint32_t nextUtf8Codepoint(const std::string& s, size_t& pos) {
  const uint8_t c = static_cast<uint8_t>(s[pos]);
  size_t len = 1;
  uint32_t cp = c;
  if ((c & 0xE0u) == 0xC0u) {
    len = 2;
    cp = c & 0x1Fu;
  } else if ((c & 0xF0u) == 0xE0u) {
    len = 3;
    cp = c & 0x0Fu;
  } else if ((c & 0xF8u) == 0xF0u) {
    len = 4;
    cp = c & 0x07u;
  }
  if (pos + len > s.size()) {  // 尾部被截断的多字节序列: 按 1 字节处理, 避免越界读
    len = 1;
    cp = c;
  }
  for (size_t k = 1; k < len; k++) {
    cp = (cp << 6) | (static_cast<uint8_t>(s[pos + k]) & 0x3Fu);
  }
  pos += len;
  return cp;
}

// 【作用】判断一个 Unicode 码点是否为"空白"(不显示墨迹, 但会占字符额度)。
// 【入参】cp —— Unicode 码点。
// 【返回值】true = 空白字符。
//   覆盖: ASCII 空格/制表/换行、U+00A0 不换行空格、U+2000~U+200A 排版空格、
//   U+2028/U+2029 行段分隔、U+3000 全角空格、U+FEFF BOM。
bool isSpaceCodepoint(uint32_t cp) {
  if (cp == 0x20 || (cp >= 0x09 && cp <= 0x0D)) return true;  // ASCII 空格/制表/换行
  if (cp == 0xA0 || cp == 0xFEFF) return true;                  // 不换行空格 / BOM
  if (cp >= 0x2000 && cp <= 0x200A) return true;                 // 各类排版空格
  if (cp == 0x2028 || cp == 0x2029) return true;                 // 行/段分隔符
  if (cp == 0x3000) return true;                                // 全角空格(中文正文缩进常见)
  return false;
}

// 【作用】把字符串里的【所有】连续空白(含全角空格/U+00A0 等不可见空白)折叠成单个 ASCII 空格,
//   并去掉首尾空白。用于消除"看不见但占额度"的字符。
// 【入参】s —— 原始文本(如书签 summary)。
// 【返回值】规范化后的文本(纯 ASCII 空格分隔, 无首尾空白)。
std::string normalizeSpaces(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  bool started = false;     // 是否已经输出过非空白字符
  bool pendingSpace = false; // 待补一个空格(遇到空白先记下, 后面确有内容才输出)
  size_t pos = 0;
  while (pos < s.size()) {
    const size_t start = pos;
    const uint32_t cp = nextUtf8Codepoint(s, pos);
    if (isSpaceCodepoint(cp)) {
      if (started) pendingSpace = true;  // 行首空白直接丢弃
    } else {
      if (pendingSpace) {
        out += ' ';
        pendingSpace = false;
      }
      out.append(s, start, pos - start);
      started = true;
    }
  }
  return out;
}

// 【作用】按"可见字符数"截断(空白不计入额度); 超出上限时在末尾追加 "..."。
//   与旧的 truncateUtf8(raw, N) 的区别: 旧版把全角空格也算进 N 个字, 导致实际可见字远少于 N。
// 【入参】s —— 已规范化的文本; maxVisibleChars —— 最多保留多少个【可见】字符。
// 【返回值】截断后的文本(未超限则原样返回; 超限时末尾带 "...")。
std::string truncateVisibleChars(const std::string& s, size_t maxVisibleChars) {
  size_t visible = 0;   // 已遇到的可见字符数
  size_t cut = s.size();  // 截断位置(字节偏移), s.size() 表示不截
  size_t pos = 0;
  while (pos < s.size()) {
    const size_t start = pos;
    const uint32_t cp = nextUtf8Codepoint(s, pos);
    if (!isSpaceCodepoint(cp)) {
      visible++;
      if (visible > maxVisibleChars) {
        cut = start;  // 第 maxVisibleChars+1 个可见字符处切断
        break;
      }
    }
  }
  if (cut >= s.size()) return s;
  std::string out = s.substr(0, cut);
  while (!out.empty() && out.back() == ' ') out.pop_back();  // 去掉尾部空格再补省略号
  return out + "...";
}

}  // namespace

// [2026-11-09 书签页与设置页标题样式统一] 本页专属 helper(独立匿名 ns, 避免与 TXT 书签页的全局符号冲突)
namespace {

// [2026-11-09 用户指令] 书签页标题栏与设置页同款: 标题带总高 = topPadding + headerHeight(Lyra 度量,
//   5 + 84 = 89)。render 与 loop 的列表起点共用本函数, 保证触摸判定与绘制不错位。
int titleBandHeight() {
  const auto& m = UITheme::getInstance().getMetrics();
  return m.topPadding + m.headerHeight;
}

// 【作用】返回 s[i] 处 UTF-8 字符的字节长度(按首字节前缀判定; 非法/孤立续字节按 1 兜底)。
// 【入参】s —— UTF-8 字符串; i —— 起始字节下标(须 < s.size())。
// 【返回值】该字符占 1~4 字节。
size_t utf8CharLen(const std::string& s, size_t i) {
  const unsigned char c = static_cast<unsigned char>(s[i]);
  if ((c & 0x80) == 0x00) return 1;  // 0xxxxxxx: ASCII
  if ((c & 0xE0) == 0xC0) return 2;  // 110xxxxx: 2 字节字符
  if ((c & 0xF0) == 0xE0) return 3;  // 1110xxxx: 3 字节字符(中文/日文/韩文等)
  if ((c & 0xF8) == 0xF0) return 4;  // 11110xxx: 4 字节字符(emoji 等)
  return 1;                          // 非法字节按 1 兜底, 保证不丢字节
}

// 【作用】在 area 内自动换行、水平 + 垂直居中绘制多行文本(空书签提示用)。
//   UTF-8 感知换行: 英文按空格分词(词整体不可断, 词间保留空格); 中文等多字节字符
//   逐字可断; 硬切只落在完整字符边界 —— 绝不切断多字节字节序列(旧版按字节切割会把
//   3 字节汉字拦腰截断, 渲染出乱码且测量宽度失真导致越界)。
// 【入参】renderer —— 绘制器; area —— 可绘制区域; text —— UTF-8 文案; fontId —— 字体档。
// 【返回值】无。
void drawWrappedCentered(const GfxRenderer& renderer, Rect area, const char* text, int fontId) {
  if (text == nullptr || text[0] == '\0' || area.width <= 0) return;
  const int lineH = renderer.getLineHeight(fontId);
  const std::string s(text);
  auto width = [&](const std::string& t) -> int {
    return renderer.getTextWidth(fontId, t.c_str(), EpdFontFamily::REGULAR);
  };

  // 1) UTF-8 感知的贪心换行
  std::vector<std::string> lines;
  std::string cur;           // 当前行已确定的内容
  std::string token;         // 当前待提交的不可断单元(英文单词 / 单个多字节字符)
  bool pendingSpace = false; // 上次提交后是否还有待处理的空格(英文词间保留空格)
  size_t i = 0;

  // 把 token 提交进 cur: 放得下直接拼; 放不下则 cur 收行, token 另起新行(自身超宽先硬切)
  auto emitToken = [&]() {
    if (token.empty()) return;
    const std::string sep = (pendingSpace && !cur.empty()) ? " " : "";
    const std::string cand = cur + sep + token;
    if (cur.empty() || width(cand) <= area.width) {
      cur = cand;
    } else {
      lines.push_back(cur);
      cur.clear();
      while (width(token) > area.width) {  // token 独占一行仍超宽 → 按字符边界硬切
        size_t next = 0;
        while (next < token.size()) {
          const size_t len = utf8CharLen(token, next);
          if (width(token.substr(0, next + len)) > area.width) break;
          next += len;
        }
        if (next == 0) next = utf8CharLen(token, 0);  // 单字符都超宽也强制切一个, 防死循环
        lines.push_back(token.substr(0, next));
        token = token.substr(next);
      }
      cur = token;
    }
    token.clear();
    pendingSpace = false;
  };

  while (i < s.size()) {
    if (s[i] == ' ') {  // 空格: 结束当前词并记录词间空格
      emitToken();
      pendingSpace = true;
      ++i;
      continue;
    }
    const size_t len = utf8CharLen(s, i);
    if (len == 1) {  // ASCII(或非法字节): 追加进当前词, 保持单词整体性
      token += s[i];
    } else {         // 多字节字符: 单字独立提交 → 中文逐字可断行
      emitToken();
      token.assign(s, i, len);
      emitToken();
    }
    i += len;
  }
  emitToken();
  if (!cur.empty()) lines.push_back(cur);
  if (lines.empty()) return;
  // 2) 整体垂直居中, 每行水平居中(drawText 的 y 为文字顶边, 行步进 = 行高)
  const int totalH = static_cast<int>(lines.size()) * lineH;
  int y = area.y + std::max(0, (area.height - totalH) / 2);
  for (const auto& ln : lines) {
    const int w = renderer.getTextWidth(fontId, ln.c_str(), EpdFontFamily::REGULAR);
    const int x = area.x + std::max(0, (area.width - w) / 2);
    renderer.drawText(fontId, x, y, ln.c_str(), true, EpdFontFamily::REGULAR);
    y += lineH;
  }
}

}  // namespace

void EpubReaderBookmarksActivity::onEnter() {
  Activity::onEnter();
  // [2026-11-07 用户指令] 书签页用白刷: period=1000000(传书屏同款) = 计数永远达不到 →
  //   本页每次刷新都走 LUT_SOFT 白闪, 不出现周期黑刷。返回阅读器时在 onExit 恢复
  //   阅读器的周期(0=翻页黑闪, 2026-11-07 同日指令), 否则白刷周期被本页的 1000000 永久覆盖。
  display.setWhiteFlashPeriod(1000000);

  if (!epub) {
    return;
  }

  if (!BookmarkFile::load(epubPath, bookmarks)) {
    bookmarks.shrink_to_fit();
  }
  LOG_DBG("EPB", "Loaded %d bookmarks for book: %s", static_cast<int>(bookmarks.size()), epubPath.c_str());

  // Trigger first update
  requestUpdate();
}

void EpubReaderBookmarksActivity::onExit() {
  // [2026-11-07 用户指令] 恢复阅读器的翻页黑闪周期(period=0 = 每帧 LUT_GC 黑闪), 见 onEnter 注释。
  display.setWhiteFlashPeriod(0);
  Activity::onExit();
}

int EpubReaderBookmarksActivity::getGutterBottom(const GfxRenderer& renderer) {
  const auto orientation = renderer.getOrientation();
  const bool isPortrait = orientation == GfxRenderer::Orientation::Portrait;
  // [2026-10-23 横屏帮助行重叠修复] 底部保留区 = 按键提示带(buttonHintsHeight=40) + 帮助行("Hold to delete")。
  //   原横屏只留 40, 恰好等于按键带高度: drawHelpText 的 y(=pageHeight-40) 就是按键带顶边,
  //   而 GfxRenderer::drawText 的 y 是文字【顶边】(内部再加 ascender), 文字向下画进
  //   Back/Open/Left/Right 提示带 → 重叠。竖屏 75 比按键带多 35px, 恰好容下帮助行, 故竖屏未暴露。
  //   横屏补一整行 LINE_HEIGHT(60): 帮助文本整体上移一行, 与按键带之间留出干净间隙。
  return isPortrait ? 75 : (40 + LINE_HEIGHT);
}

int EpubReaderBookmarksActivity::getListHeight(const GfxRenderer& renderer) {
  const auto pageHeight = renderer.getScreenHeight();
  // [2026-11-09] 标题带高改 titleBandHeight()(topPadding+headerHeight, 与设置页同款), 原 LINE_HEIGHT(60)
  return pageHeight - getGutterBottom(renderer) - titleBandHeight();
}

void EpubReaderBookmarksActivity::loop() {
  // [2026-11-23 迭代18/21 修复] 删除确认弹窗关闭后的按键释放沿吞没: 弹窗按 OptionPopup 的
  //   wasPressed(Confirm/Back)【按下】沿动作并随即关闭, 用户松手的【释放】下一帧会泄漏 ——
  //   Confirm 释放 → openBookmark() 跳到相邻书签页(删除/取消都中招);
  //   Back 释放 → 退出书签列表回阅读页(用户报告"取消删除后回到阅读页")。
  //   吞没窗口内持续 return(关闭键还按住时也防长按重触发删除弹窗), 释放沿到达或 2s 超时兜底后恢复。
  if (swallowNextConfirmRelease_ || swallowNextBackRelease_) {
    // [迭代21回归修复 2026-11-24] 消费释放沿的那一帧必须【直接 return】—— wasReleased 是
    //   本帧快照, 吞掉标志后若落回下方正常处理, 同帧的 wasReleased(Confirm) 仍为真 →
    //   openBookmark() 跳到剩余书签页(实测: 删除书签后自动跳到 spine 3 page 1, 阅读位置
    //   被覆盖保存)。迭代18 旧版"无条件 return"没这个问题, 迭代21 扩展时引入, 现修正。
    if (swallowNextConfirmRelease_ && mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      swallowNextConfirmRelease_ = false;
      requestUpdate();
      return;  // 释放沿已吞, 本帧到此为止
    }
    if (swallowNextBackRelease_ && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      swallowNextBackRelease_ = false;
      requestUpdate();
      return;  // 释放沿已吞, 本帧到此为止
    }
    if (millis() - swallowStartMs_ < 2000) {
      requestUpdate();
      return;  // 关闭键仍在按住(防长按重触发删除弹窗), 继续吞
    }
    swallowNextConfirmRelease_ = false;
    swallowNextBackRelease_ = false;  // 2s 超时兜底, 恢复正常交互
  }

  auto openBookmark = [this] {
    if (bookmarks.empty()) {
      return;
    }
    auto bookmark = bookmarks.at(selectorIndex);
    ProgressChangeResult result{};
    result.xpath = bookmark.xpath;
    result.percentage = bookmark.percentage;
    result.hasSavedProgress = true;
    if (bookmark.computedChapterPageCount > 0 && bookmark.computedChapterProgress < bookmark.computedChapterPageCount &&
        bookmark.computedSpineIndex < epub->getSpineItemsCount()) {
      result.spineIndex = bookmark.computedSpineIndex;
      result.page = bookmark.computedChapterProgress;
      result.totalPages = bookmark.computedChapterPageCount;
    }
    setResult(std::move(result));
    finish();
  };

  // Delete confirmation popup
  // [2026-11-23 迭代21] 弹窗关闭帧记录"此刻仍按住的键", 置吞没标志(见 loop() 顶部说明):
  //   覆盖 确认删除/确认取消(Confirm 按下) 与 Back 取消(按下) 全部按键关闭路径; 触摸关闭
  //   (点选项/点弹窗外)无按键按下, 两标志均 false, 不误吞后续按键。
  if (confirmPopup.handleInput(mappedInput, [this] { requestUpdate(); })) {
    if (!confirmPopup.isActive()) {
      swallowNextConfirmRelease_ = mappedInput.isPressed(MappedInputManager::Button::Confirm);
      swallowNextBackRelease_ = mappedInput.isPressed(MappedInputManager::Button::Back);
      if (swallowNextConfirmRelease_ || swallowNextBackRelease_) {
        swallowStartMs_ = millis();
      }
    }
    return;
  }
  if (confirmingDelete) {
    // Popup dismissed without a selection (Back button or tap outside): cancel delete
    confirmingDelete = false;
    requestUpdate();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    ActivityResult result;
    result.isCancelled = true;
    setResult(std::move(result));
    finish();
    return;
  }

  const auto orientation = renderer.getOrientation();
  const bool isPortraitInverted = orientation == GfxRenderer::Orientation::PortraitInverted;
  const bool isLandscapeCw = orientation == GfxRenderer::Orientation::LandscapeClockwise;
  const bool isLandscapeCcw = orientation == GfxRenderer::Orientation::LandscapeCounterClockwise;
  const int hintGutterWidth = (isLandscapeCw || isLandscapeCcw) ? 40 : 0;
  const int contentX = isLandscapeCw ? hintGutterWidth : 0;
  const int contentWidth = renderer.getScreenWidth() - hintGutterWidth;
  const int contentY = isPortraitInverted ? 50 : 0;
  // [2026-11-09] 标题带高与 render 同源(titleBandHeight = topPadding + headerHeight, 设置页同款)
  const int listY = contentY + titleBandHeight();
  const int listHeight = getListHeight(renderer);
  // [2026-11-07 参考 TXT 书签页] 与 render 的 drawList 共用同一自定义行高(单行行高 + 上下各 15px):
  //   rowTouch 按该行高换算命中行, 与 drawList(rowHeightOverride=rowStep) 的行布局完全一致;
  //   翻页步长(下一页/上一页)也用同一 pageItems, 保证翻页行数与每页显示行数匹配。
  //   [2026-11-07] 标题恢复【单行】显示(不再拆两行), 行高回到 70 → 每页 9 行。
  const int rowStep = GUI.getListRowStep(false) + LIST_TEXT_PAD_VERT * 2;
  const int pageItems = std::max(1, listHeight / rowStep);
  // [2026-11-14] 触摸命中必须与 drawList 的 pageStartOverride 用同一视口页首项,
  //   否则滑动翻页后点屏幕上第 N 行会命中"原选中项所在页"的第 N 个书签。
  const int pageStart = listPageStart(selectorIndex, pageItems);
  int row = 0;
  // 作用: mappedInput.rowTouch(row, top, rowStep, rowCount, xStart, xEnd) —— 命中列表行:
  //   row 输出页内行号(y-top)/rowStep; Down=触摸按下, Tap=完整点击, None=未命中。
  //   rowCount 传 min(pageItems, size): 空列表返回 None, 末页不足一页时不误命中空白区。
  const auto touch = mappedInput.rowTouch(row, listY, rowStep, std::min<int>(pageItems, bookmarks.size()),
                                          contentX, contentX + contentWidth);
  if (touch != MappedInputManager::RowTouch::None) {
    const int tappedRow = pageStart + row;
    if (touch == MappedInputManager::RowTouch::Down) {  // 按下 = 选中
      if (selectorIndex != tappedRow) {
        selectorIndex = tappedRow;
        requestUpdate();
      }
      return;
    }
    // Tap = 打开(跳转)
    selectorIndex = tappedRow;
    openBookmark();
    return;
  }

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up && !bookmarks.empty()) {
    // 作用: turnListPage() —— 只翻视口, selectedIndex 保持不变(滑动后原选中项不动)。
    turnListPage(selectorIndex, static_cast<int>(bookmarks.size()), pageItems, true);
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down && !bookmarks.empty()) {
    // 作用: turnListPage() —— 只翻视口, selectedIndex 保持不变(滑动后原选中项不动)。
    turnListPage(selectorIndex, static_cast<int>(bookmarks.size()), pageItems, false);
    requestUpdate();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {  // Open
    openBookmark();
    return;
  }

  if (mappedInput.isPressed(MappedInputManager::Button::Confirm) && mappedInput.getHeldTime() > ENTER_DELETE_MODE_MS) {
    if (bookmarks.empty()) {
      return;
    }
    confirmingDelete = true;
    const char* options[] = {tr(STR_CANCEL), tr(STR_DELETE)};
    confirmPopup.show(tr(STR_CONFIRM_DELETE_BOOKMARK), options, 2, 0, [this](int idx) {
      confirmingDelete = false;
      if (idx == 1) {
        deleteSelectedBookmark();
      }
      requestUpdate();
    });
    requestUpdate();
  }

  buttonNavigator.onNextRelease([this] {
    selectorIndex = ButtonNavigator::nextIndex(selectorIndex, bookmarks.size());
    requestUpdate();
  });

  buttonNavigator.onPreviousRelease([this] {
    selectorIndex = ButtonNavigator::previousIndex(selectorIndex, bookmarks.size());
    requestUpdate();
  });

  buttonNavigator.onNextContinuous([this, pageItems] {
    selectorIndex = ButtonNavigator::nextPageIndex(selectorIndex, bookmarks.size(), pageItems);
    requestUpdate();
  });

  buttonNavigator.onPreviousContinuous([this, pageItems] {
    selectorIndex = ButtonNavigator::previousPageIndex(selectorIndex, bookmarks.size(), pageItems);
    requestUpdate();
  });
}

void EpubReaderBookmarksActivity::deleteSelectedBookmark() {
  // [2026-11-23 迭代21] 关闭键释放沿的吞没已统一上移到 loop() 的弹窗关闭帧处理
  //   (覆盖 Confirm 确认删除/取消 与 Back 取消全部路径), 此处不再重复置位。
  bookmarks.erase(bookmarks.begin() + selectorIndex);
  if (!BookmarkFile::save(epubPath, bookmarks)) {
    LOG_ERR("EPB", "Failed to save bookmarks after delete");
  }

  // Move selector up if we deleted the last item
  if (selectorIndex >= bookmarks.size() && selectorIndex > 0) {
    selectorIndex--;
  }

  // [2026-11-23 迭代18 用户指令] 删完书签【保留在书签列表页】(含删到空列表: 显示空态提示),
  //   不再自动 finish 退回阅读页。返回上一级统一走 Back → 父侧重开阅读菜单。
}

void EpubReaderBookmarksActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const auto orientation = renderer.getOrientation();
  // Landscape orientation: reserve a horizontal gutter for button hints.
  const bool isLandscapeCw = orientation == GfxRenderer::Orientation::LandscapeClockwise;
  const bool isLandscapeCcw = orientation == GfxRenderer::Orientation::LandscapeCounterClockwise;
  // Inverted portrait: reserve vertical space for hints at the top.
  const bool isPortraitInverted = orientation == GfxRenderer::Orientation::PortraitInverted;
  const bool isPortrait = orientation == GfxRenderer::Orientation::Portrait;
  const int hintGutterWidth = (isLandscapeCw || isLandscapeCcw) ? 40 : 0;
  // Landscape CW places hints on the left edge; CCW keeps them on the right.
  const int contentX = isLandscapeCw ? hintGutterWidth : 0;
  const int contentWidth = pageWidth - hintGutterWidth;
  const int hintGutterHeight = isPortraitInverted ? 50 : 0;
  const int hintGutterBottom = getGutterBottom(renderer);
  const int contentY = hintGutterHeight;
  // [2026-11-09 用户指令] 书签页标题改用 GUI.drawHeader(与设置页标题栏完全同款: NOTOSANS_14 BOLD
  //   标题 + 右侧电池图标 + 底部 3px 分隔线, 见 SettingsActivity::paintUnderlyingContent :719)。
  //   副标题传 nullptr(drawHeader 内部有空指针保护, LyraTheme.cpp:324)。
  //   标题带高 titleBandHeight() = topPadding + headerHeight(89, 原 LINE_HEIGHT=60), 列表区随之下移,
  //   loop() 的触摸判定/翻页步长已同步改用同一函数, 不会错位。
  const auto& metrics = UITheme::getInstance().getMetrics();
  GUI.drawHeader(renderer, Rect{contentX, contentY + metrics.topPadding, contentWidth, metrics.headerHeight},
                 tr(STR_BOOKMARKS), nullptr);
  const int listY = contentY + titleBandHeight();  // Reserve vertical space for header
  const int listHeight = getListHeight(renderer);
  const int numBookmarks = bookmarks.size();

  const auto getBookmarkTitle = [this](int index) {
    // [2026-11-07 用户指令] 书签标题单行显示, 最多 15 个可见字, 超出的才补 "..."。
    //   两步处理:
    //   ① normalizeSpaces: 把正文里的全角空格/U+00A0 等"看不见但占额度"的空白折叠掉,
    //      否则第一行只显示几个字、右侧留一大片空白(2026-11-07 实机截图根因)。
    //   ② truncateVisibleChars: 额度按【可见字符】计(空白不计入), 超过 15 字才截断并补 "..."。
    const auto& raw = bookmarks.at(confirmingDelete ? selectorIndex : index).summary;
    return truncateVisibleChars(normalizeSpaces(raw), kBookmarkTitleMaxChars);
  };
  // [2026-11-07 用户指令] 字号对齐"选择章节"页(EpubReaderChapterSelectionActivity 用 UI_12 档)。
  //   drawList 的标题字号档由 useLargeFont = (rowSubtitle == nullptr) && (rowH >= 60) 决定:
  //   本页 rowH = 70 ≥ 60, 若副标题传 nullptr 会升档到 NOTOSANS_14(比选章页大一号)。
  //   故传一个【恒为空】的副标题回调: 副标题不画任何东西, 但把字号钉在 UI_12 档。
  //   (主题侧: 空副标题 → 按单行垂直居中排版, 值列与标题同行, 见 LyraTheme.cpp drawList)
  const auto emptySubtitle = [](int index) { return std::string(); };
  // [2026-11-07 参考 TXT 书签页] 百分比从下方副标题(上下结构)移到右侧值列(左右结构):
  //   drawList 的 rowValue 参数 = 右对齐值列, 与标题同一行。
  //   副标题原有的 章内页码(x/y) 与 TOC 章节标题按用户指令整体删除, 每行只留 图标 + 标题 + 百分比。
  const auto getBookmarkValue = [this](int index) -> std::string {
    const auto& b = bookmarks.at(confirmingDelete ? selectorIndex : index);
    return std::to_string(static_cast<int>(std::clamp(b.percentage, 0.0f, 1.0f) * 100.0f + 0.5f)) + "%";
  };
  const auto getBookmarkIcon = [isPortrait](int index) {
    // only enabled icon in portrait mode due to limitation with rotating icons for other orientations
    return isPortrait ? UIIcon::Bookmark : UIIcon::None;
  };

  if (numBookmarks > 0) {
    // [2026-11-07 参考 TXT 书签页] 行内文字上下边距各 +15(行高 +30): drawList 内部垂直居中,
    //   行高加 30 → 文字下移 15 且上下各多 15px 留白; 用 getListRowStep(false) 做基准,
    //   与 loop() 的触摸判定(rowTouch)/翻页步长共用同一行高。
    //   [2026-11-07] 标题恢复单行 → 行高 70(每页 9 行), 与 loop() 的 rowStep 一致。
    const int rowH = GUI.getListRowStep(false) + LIST_TEXT_PAD_VERT * 2;
    // iconSizeOverride = 24: 书签图标保持 24px(主题默认在"有副标题"时按 32px 预留图标位),
    //   这里显式指定 24, 免得图标无谓变大、还多吃掉 8px 标题宽度。
    if (confirmingDelete) {
      // Render just the selected item near the top; the confirmation popup occupies the center
      GUI.drawList(renderer, Rect{contentX, listY, contentWidth, LINE_HEIGHT}, 1, 0, getBookmarkTitle,
                   emptySubtitle, getBookmarkIcon, getBookmarkValue, false, nullptr, rowH, 24, -1, -1, -1);  // 空态单行: 不走视口
    } else {
      GUI.drawList(renderer, Rect{contentX, listY, contentWidth, listHeight}, numBookmarks, selectorIndex,
                   getBookmarkTitle, emptySubtitle, getBookmarkIcon, getBookmarkValue, false, nullptr, rowH, 24, -1, -1, listPageStartOverride(selectorIndex));

      GUI.drawHelpText(renderer, Rect{contentX, pageHeight - hintGutterBottom, contentWidth, LINE_HEIGHT},
                       tr(STR_HOLD_OPEN_TO_DELETE));
    }
  } else {
    // [2026-11-09 用户指令] 无任何书签时的空态提示(中英双语, STR_BOOKMARKS_EMPTY):
    //   在列表区按宽度自动换行 + 水平垂直居中(见匿名 ns 的 drawWrappedCentered)。
    drawWrappedCentered(renderer, Rect{contentX, listY, contentWidth, listHeight}, tr(STR_BOOKMARKS_EMPTY),
                        UI_12_FONT_ID);
  }

  if (confirmPopup.processRender(renderer, mappedInput)) return;

  const auto confirmLabel = bookmarks.size() > 0 ? tr(STR_OPEN) : "";
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), confirmLabel, tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}
