// TxtReaderBookmarksActivity.cpp —— TXT 阅读器书签列表(模型自 EpubReaderBookmarksActivity)
//
// 本文件引入的头文件及其提供的【宏 / 类型 / 函数】:
//   "TxtReaderBookmarksActivity.h" —— 本 Activity 声明(bookPath / pageOffsets / bookmarks 等)
//   <GfxRenderer.h>          —— GfxRenderer(clearScreen/drawText/displayBuffer/getOrientation/getScreen*
//                               /getTextWidth/getLineHeight)
//   <I18n.h>                —— I18N / tr() / StrId
//   <algorithm>             —— std::max(底部留白/列表高度计算)
//   <vector>                —— std::vector(drawWrappedCentered 的换行行缓存)
//   <string>                —— std::string(truncateUtf8 返回值)
//   "TxtBookmarkFile.h"     —— TxtBookmarkFile::load/save(按书读写 TXT 书签 JSON)
//   "MappedInputManager.h"   —— MappedInputManager(Button / wasReleased / wasScreenTapped / getHeldTime)
//   "components/UITheme.h"   —— GUI(drawList/drawHelpText/drawButtonHints)
//   "fontIds.h"              —— UI_12_FONT_ID(标题字号)

#include "TxtReaderBookmarksActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>

#include <algorithm>
#include <string>
#include <vector>

#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/TxtBookmarkFile.h"

namespace {
constexpr int ENTER_DELETE_MODE_MS = 700;  // 长按进入删除确认模式的时长阈值
constexpr int LINE_HEIGHT = 60;            // 列表项行高(留白 + 图标区)
// [2026-11-07 用户指令] 书签标题/页码文字在行内的上下边距各 +20:
//   drawList 内部文字垂直居中(textY = itemY + (rowH-lineH)/2), 行高加 30 → 文字下移 15 且上下各多 15px。
//   通过给 drawList 传 rowHeightOverride = getListRowStep(false) + LIST_TEXT_PAD_VERT*2 实现。
constexpr int LIST_TEXT_PAD_VERT = 15;     // 行内文字上下边距增量(单侧, 行高共 +30)

// 【作用】UTF-8 按显示字符数截断: 统计完整 Unicode 字符数(ASCII 1 字节=1 字, CJK 3 字节=1 字),
//   超过 maxChars 个字则截到 maxChars 字节边界并追加 "..."。用于书签标题限 5 字显示。
// 【入参】s —— UTF-8 编码字符串(已 sanitize); maxChars —— 最大显示字符数(如 5)
// 【返回值】截断后的 std::string; 未超长则原样返回(无拷贝)
std::string truncateUtf8(const std::string& s, size_t maxChars) {
  size_t charCount = 0;
  size_t bytePos = 0;
  while (bytePos < s.size() && charCount < maxChars) {
    const uint8_t c = static_cast<uint8_t>(s[bytePos]);
    if (c < 0x80) bytePos += 1;              // ASCII (1 字节)
    else if ((c & 0xE0) == 0xC0) bytePos += 2;  // 2 字节 (拉丁扩展等)
    else if ((c & 0xF0) == 0xE0) bytePos += 3;  // 3 字节 (CJK 中文)
    else if ((c & 0xF8) == 0xF0) bytePos += 4;  // 4 字节 (emoji 等)
    else bytePos += 1;                       // 非法首字节, 跳 1
    charCount++;
  }
  if (bytePos < s.size()) {
    return s.substr(0, bytePos) + "...";
  }
  return s;
}

// [2026-11-09 书签页与设置页标题样式统一] 本页专属 helper(匿名 ns, 与 EPUB 书签页各持一份, 不出全局符号)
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

void TxtReaderBookmarksActivity::onEnter() {
  Activity::onEnter();

  if (!TxtBookmarkFile::load(bookPath, bookmarks)) {
    bookmarks.shrink_to_fit();
  }
  LOG_DBG("TBK", "Loaded %d TXT bookmarks for book: %s", static_cast<int>(bookmarks.size()), bookPath.c_str());

  requestUpdate();
}

void TxtReaderBookmarksActivity::onExit() { Activity::onExit(); }

int TxtReaderBookmarksActivity::getGutterBottom(const GfxRenderer& renderer) {
  const auto orientation = renderer.getOrientation();
  const bool isPortrait = orientation == GfxRenderer::Orientation::Portrait;
  // [2026-10-23 横屏帮助行重叠修复] 底部保留区 = 按键提示带(buttonHintsHeight=40) + 帮助行("Hold to delete")。
  //   原横屏只留 40, 恰好等于按键带高度: drawHelpText 的 y(=pageHeight-40) 就是按键带顶边,
  //   而 GfxRenderer::drawText 的 y 是文字【顶边】(内部再加 ascender), 文字向下画进
  //   Back/Open/Left/Right 提示带 → 重叠。竖屏 75 比按键带多 35px, 恰好容下帮助行, 故竖屏未暴露。
  //   横屏补一整行 LINE_HEIGHT(60): 帮助文本整体上移一行, 与按键带之间留出干净间隙。
  return isPortrait ? 75 : (40 + LINE_HEIGHT);
}

int TxtReaderBookmarksActivity::getListHeight(const GfxRenderer& renderer) {
  const auto pageHeight = renderer.getScreenHeight();
  // [2026-11-09] 标题带高改 titleBandHeight()(topPadding+headerHeight, 与设置页同款), 原 LINE_HEIGHT(60)
  return pageHeight - getGutterBottom(renderer) - titleBandHeight();
}

int TxtReaderBookmarksActivity::pageIndexForOffset(size_t offset) const {
  // [2026-10-26 索引 SD 驻留] 反查委托给父阅读器注入的回调(RAM/SD 两种索引形态统一在父侧处理)
  return pageLocator ? pageLocator(offset) : 0;
}

void TxtReaderBookmarksActivity::loop() {
  // [2026-11-23 迭代18/21 修复] 删除确认弹窗关闭后的按键释放沿吞没(与 EPUB 书签页同构):
  //   弹窗按 wasPressed(Confirm/Back)【按下】沿动作并随即关闭, 用户松手的【释放】下一帧泄漏 ——
  //   Confirm 释放 → openBookmark() 跳到相邻书签页(删除/取消都中招);
  //   Back 释放 → 退出书签列表回阅读页(用户报告"取消删除后回到阅读页")。
  //   吞没窗口内持续 return(关闭键还按住时也防长按重触发删除弹窗), 释放沿到达或 2s 超时兜底后恢复。
  if (swallowNextConfirmRelease_ || swallowNextBackRelease_) {
    // [迭代21回归修复 2026-11-24] 消费释放沿的那一帧必须【直接 return】—— wasReleased 是
    //   本帧快照, 吞掉标志后若落回下方正常处理, 同帧的 wasReleased(Confirm) 仍为真 →
    //   openBookmark() 跳到剩余书签页(与 EPUB 书签页同源回归)。迭代18 旧版"无条件 return"
    //   没这个问题, 迭代21 扩展时引入, 现修正。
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

  // 选中某书签 → 反查页码并回传 PageResult, 由父阅读器跳转。
  auto openBookmark = [this] {
    if (bookmarks.empty()) return;
    const auto& entry = bookmarks.at(selectorIndex);
    const int page = pageIndexForOffset(entry.offset);
    // 回传 1-based 显示页, 与 PdfReaderActivity 的 PageResult 语义一致(父侧再 -1)。
    setResult(PageResult{static_cast<uint32_t>(page + 1)});
    finish();
  };

  // 删除确认弹窗优先处理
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
    // 弹窗被取消(返回键或点对话框外): 退出删除模式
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

  // 触摸列表选择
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
  // [2026-11-07 用户指令] 与 render 的 drawList 共用同一自定义行高(单行行高 + 上下各 15px):
  //   rowTouch 按该行高换算命中行, 与 drawList(rowHeightOverride=rowStep) 的行布局完全一致;
  //   翻页步长(下一页/上一页)也用同一 pageItems, 保证翻页行数与每页显示行数匹配。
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

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {  // 打开(跳转)
    openBookmark();
    return;
  }

  // 长按确认(>700ms)进入删除确认
  if (mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
      mappedInput.getHeldTime() > ENTER_DELETE_MODE_MS) {
    if (bookmarks.empty()) return;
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

void TxtReaderBookmarksActivity::deleteSelectedBookmark() {
  // [2026-11-23 迭代21] 关闭键释放沿的吞没已统一上移到 loop() 的弹窗关闭帧处理
  //   (覆盖 Confirm 确认删除/取消 与 Back 取消全部路径), 此处不再重复置位。
  bookmarks.erase(bookmarks.begin() + selectorIndex);
  if (!TxtBookmarkFile::save(bookPath, bookmarks)) {
    LOG_ERR("TBK", "Failed to save TXT bookmarks after delete");
  }

  // 删掉最后一项时把高亮上移
  if (selectorIndex >= bookmarks.size() && selectorIndex > 0) {
    selectorIndex--;
  }

  // [2026-11-23 迭代18 用户指令] 删完书签【保留在书签列表页】(含删到空列表: 显示空态提示),
  //   不再自动 finish 退回阅读页。返回上一级统一走 Back → 父侧重开阅读菜单。
}

void TxtReaderBookmarksActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const auto orientation = renderer.getOrientation();
  const bool isLandscapeCw = orientation == GfxRenderer::Orientation::LandscapeClockwise;
  const bool isLandscapeCcw = orientation == GfxRenderer::Orientation::LandscapeCounterClockwise;
  const bool isPortraitInverted = orientation == GfxRenderer::Orientation::PortraitInverted;
  const bool isPortrait = orientation == GfxRenderer::Orientation::Portrait;
  const int hintGutterWidth = (isLandscapeCw || isLandscapeCcw) ? 40 : 0;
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
    // [2026-11-07 用户指令] 书签标题限 5 个字以内, 超出显示 "..."。
    //   summary 是 UTF-8 编码, CJK 3 字节/字; truncateUtf8 按显示字符数截断(非字节数)。
    const auto& raw = bookmarks.at(confirmingDelete ? selectorIndex : index).summary;
    return truncateUtf8(raw, 5);
  };
  // [2026-11-07 用户指令] 页数从下方副标题(上下结构)移到右侧值列(左右结构):
  //   drawList 的 rowValue 参数 = 右对齐值列, 与标题同一行; rowSubtitle 传 nullptr 关掉上下结构。
  //   页号数据源仍与跳转(openBookmark → pageIndexForOffset)同一源, 避免列表显示与跳转落点矛盾。
  //   [2026-11-05 修复·页号双数据源矛盾] 原显示存档的 b.page+1 —— 那是创建时的分页页号,
  //   分页漂移后过时; 现统一用 offset 反查当前分页的 pageIndexForOffset。
  const auto getBookmarkPage = [this](int index) -> std::string {
    const auto& b = bookmarks.at(confirmingDelete ? selectorIndex : index);
    return std::to_string(pageIndexForOffset(b.offset) + 1);
  };
  const auto getBookmarkIcon = [isPortrait](int index) {
    // 仅竖屏显示图标(其它方向的图标旋转支持有限)
    return isPortrait ? UIIcon::Bookmark : UIIcon::None;
  };

  if (numBookmarks > 0) {
    // [2026-11-07 用户指令] 书签标题/页码文字行内上下边距各 +20:
    //   drawList 内部文字垂直居中(textY = itemY + (rowH-lineH)/2, LyraTheme.cpp:570), 页码 valueY=textY 同行。
    //   行高加 30(=LIST_TEXT_PAD_VERT*2) → 文字下移 15 且上下各多 15px 留白, 页码同步下移。
    //   用 getListRowStep(false)(无副标题单行行高)做基准, 与触摸判定/翻页步长共用同一行高。
    const int rowH = GUI.getListRowStep(false) + LIST_TEXT_PAD_VERT * 2;
    if (confirmingDelete) {
      // rowSubtitle=nullptr 关掉上下结构; rowValue=getBookmarkPage 页数右对齐(左右结构)
      GUI.drawList(renderer, Rect{contentX, listY, contentWidth, LINE_HEIGHT}, 1, 0, getBookmarkTitle,
                   nullptr, getBookmarkIcon, getBookmarkPage, false, nullptr, rowH, -1, -1, -1, -1);  // 空态单行: 不走视口
    } else {
      GUI.drawList(renderer, Rect{contentX, listY, contentWidth, listHeight}, numBookmarks, selectorIndex,
                   getBookmarkTitle, nullptr, getBookmarkIcon, getBookmarkPage, false, nullptr, rowH, -1, -1, -1, listPageStartOverride(selectorIndex));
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
