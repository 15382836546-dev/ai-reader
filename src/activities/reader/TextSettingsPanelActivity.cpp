#include "TextSettingsPanelActivity.h"

#include <Arduino.h>  // millis() —— 字体 tab 分片扫描预算与节流重绘
#include <Epub/ParsedText.h>
#include <Epub/hyphenation/Hyphenator.h>  // [2026-11-28 样式开关接入预览] 断句语言缓存设置
#include <GfxRenderer.h>

#include <algorithm>
#include <cstring>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "ReaderFontSizes.h"
#include "SdCardFontSystem.h"  // 全局 sdFontSystem: 字号/字体选中即生效时 ensureLoaded 换装 SD 实例
#include "activities/RenderLock.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookStylePref.h"  // [2026-11-26 本书样式] 本书模式提交整套写回 bookstyle.bin
#include "util/TaskWatchdog.h"   // resetTaskWatchdogIfSubscribed() —— 扫描分片拍末喂狗

// 匿名 namespace: 页内私有常量与小工具(零全局符号泄漏)。
namespace {

// 版式页行号(与 TextSettingsPanelActivity.h kLayoutRows 注释一致; 行序对齐参考截图)。
//   [2026-11-26 用户指令"文字设置里的布局的词间距不要了, 移除掉, 不要生效"] 原第 1 行
//   「词间距」已删 → 行号整体前移, 共 6 行。
constexpr int kRowLineSpacing = 0;
constexpr int kRowLetterSpacing = 1;
constexpr int kRowParaSpacing = 2;
constexpr int kRowIndent = 3;
constexpr int kRowAlignment = 4;
constexpr int kRowMargin = 5;

// 行距 7 档标签(1.0 默认 / 1.1 / 1.2 / 1.3 / 1.45 / 1.6 / 1.75), 列表索引 = 行距档位值。
constexpr StrId kLineSpacingIds[] = {StrId::STR_LS_MUL_100, StrId::STR_LS_MUL_110, StrId::STR_LS_MUL_120,
                                     StrId::STR_LS_MUL_130, StrId::STR_LS_MUL_145, StrId::STR_LS_MUL_160,
                                     StrId::STR_LS_MUL_175};
constexpr int kLineSpacingLevels = static_cast<int>(std::size(kLineSpacingIds));

// 字间距档位 → 每字像素(0 = 现状)。
constexpr uint8_t kLetterSpacingPx[] = {0, 1, 2, 3, 4};
constexpr int kLetterSpacingLevels = static_cast<int>(std::size(kLetterSpacingPx));
// 段落缩进档位 → 首行缩进字符数(0 = 顶格)。
constexpr uint8_t kIndentChars[] = {0, 2, 4, 6, 8};
constexpr int kIndentLevels = static_cast<int>(std::size(kIndentChars));

// 存储值 → 档位索引(就近向上取档; 越界回落默认档)。
uint8_t letterSpacingLevelOf(const uint8_t px) { return (px < kLetterSpacingLevels) ? px : 4; }
uint8_t indentLevelOf(const uint8_t chars) {
  for (int i = 0; i < kIndentLevels; ++i) {
    if (kIndentChars[i] >= chars) return static_cast<uint8_t>(i);
  }
  return 2;  // 4 字(默认)
}

// 对齐 值↔列表索引 映射(与设置页同款三项: 截断+对齐/右对齐/左对齐;
//   PARAGRAPH_ALIGNMENT 枚举值非连续, 必须经映射表)。
constexpr CrossPointSettings::PARAGRAPH_ALIGNMENT kAlignValues[] = {
    CrossPointSettings::JUSTIFIED, CrossPointSettings::RIGHT_ALIGN, CrossPointSettings::LEFT_ALIGN};
constexpr StrId kAlignIds[] = {StrId::STR_ALIGN_TRUNCATE, StrId::STR_ALIGN_RIGHT, StrId::STR_ALIGN_LEFT};
constexpr int kAlignChoiceCount = 3;
// 预览引擎用: 档位索引 → CssTextAlign(与 kAlignIds 一一对应)。
constexpr CssTextAlign kAlignCss[] = {CssTextAlign::Justify, CssTextAlign::Right, CssTextAlign::Left};

// [v7.2] 段间距三档标签(复用旧 TXT 菜单键; 索引 = SETTINGS.extraParagraphSpacing 0/1/2)。
constexpr StrId kParaSpacingIds[] = {StrId::STR_TIGHT, StrId::STR_NORMAL, StrId::STR_WIDE};

int alignmentToIndex(const uint8_t v) {
  for (int i = 0; i < kAlignChoiceCount; ++i) {
    if (static_cast<uint8_t>(kAlignValues[i]) == v) return i;
  }
  return 0;  // CENTER_ALIGN/BOOK_STYLE 等未入选档回落"截断+对齐"(与设置页同口径)
}

// 页边距档位: 5..40 步进 5(与 CrossPointSettings::SCREEN_MARGIN_* 一致), 共 8 档循环。
constexpr uint8_t kMarginMin = CrossPointSettings::SCREEN_MARGIN_MIN;
constexpr uint8_t kMarginMax = CrossPointSettings::SCREEN_MARGIN_MAX;
constexpr uint8_t kMarginStep = CrossPointSettings::SCREEN_MARGIN_STEP;

uint8_t nextMargin(const uint8_t m) {
  return (m + kMarginStep > kMarginMax) ? kMarginMin : static_cast<uint8_t>(m + kMarginStep);
}

// ---- [v8 字体 tab] 扫描辅助(与 MyFontsActivity 匿名区同口径, 移植件) ----
// 【作用】文件名后缀判断(大小写敏感, 与 SdCardFontRegistry::hasBundleExtension 同口径)。
bool endsWith(const char* s, const char* suffix) {
  const size_t len = strlen(s);
  const size_t suf = strlen(suffix);
  return len > suf && strcmp(s + len - suf, suffix) == 0;
}
// 【作用】"FamilyName.font" → "FamilyName"(去 .font 扩展名作为显示名/家族名)。
std::string stripFontExt(const char* name) {
  const size_t len = strlen(name);
  const size_t ext = strlen(".font");
  return std::string(name, len - ext);
}
// 【作用】目录路径 + 条目名拼绝对路径: 根目录("/")不再产生 "//name" 双斜杠。
std::string joinPath(const std::string& dir, const char* name) {
  if (!dir.empty() && dir.back() == '/') return dir + name;
  return dir + "/" + name;
}

}  // namespace

TextSettingsPanelActivity::TextSettingsPanelActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                                     const SdCardFontRegistry* fontRegistry,
                                                     CrossPointSettings::BookStyleOverride* bookStyle,
                                                     const char* bookCachePath)
    : Activity("TextSettingsPanel", renderer, mappedInput),
      fontRegistry_(fontRegistry),
      bookStyle_(bookStyle),
      bookCachePath_(bookCachePath != nullptr ? bookCachePath : ""),
      // [2026-11-26 本书样式] 快照源: 本书覆盖激活 → 本书记录, 否则 → 全局 SETTINGS。
      pendingLineSpacing_(bookMode() ? bookStyle_->lineSpacingPct : SETTINGS.lineSpacingPct),
      pendingLetterSpacing_(letterSpacingLevelOf(bookMode() ? bookStyle_->letterSpacingPx : SETTINGS.letterSpacingPx)),
      pendingParaSpacing_([&] {
        const uint8_t v = bookMode() ? bookStyle_->extraParagraphSpacing : SETTINGS.extraParagraphSpacing;
        return v <= 2 ? v : uint8_t{1};
      }()),
      pendingIndent_(indentLevelOf(bookMode() ? bookStyle_->paraIndentChars : SETTINGS.paraIndentChars)),
      pendingAlignment_(bookMode() ? bookStyle_->paragraphAlignment : SETTINGS.paragraphAlignment),
      pendingMargin_(bookMode() ? bookStyle_->screenMargin : SETTINGS.screenMargin),
      // [v8 样式 tab] 暂存源同样按生效值分派(本书模式=本书记录, 全局模式=SETTINGS)。
      pendingFocus_(bookMode() ? bookStyle_->focusReadingEnabled
                               : static_cast<uint8_t>(SETTINGS.focusReadingEnabled != 0 ? 1 : 0)),
      pendingHyph_(bookMode() ? bookStyle_->hyphenationEnabled
                              : static_cast<uint8_t>(SETTINGS.hyphenationEnabled != 0 ? 1 : 0)),
      // 字号列表的家族口径同样跟随生效值(本书覆盖激活 → 本书字体家族)。
      // [2026-11-26 用户指令] 字号 tab 隐藏 12pt(及以下)档: CJK 在 12pt 下笔画粘连不可读
      //   (字体系统自身的下限就是 kMinCjkPointSize=14, 见 SdCardFontSystem.cpp), 小档
      //   只会误导选择。当前已存 12pt 的设备列表里无选中行, 随手选 14/16 即写回。
      //   注: 隐藏的是"可选档", 已存的 fontPointSize=12 仍可渲染(阅读器端不改)。
      sizes_() {
    // [2026-11-26 修复"换字体后字号页仍是旧家族的档"] 字号档 = 【当前生效家族】实际提供的
    //   字号, 家族口径走 effSdFontFamily()(本书有字体 → 本书家族; 否则 → 全局家族)。
    //   旧写法在本书档案激活时取 bookStyle_->family, 而懒建档的档案 family 为空
    //   (只改字号没改字体)→ 退回内置字号集, 列表与实际家族对不上。
    rebuildSizes();
  }

// 【作用】按【当前生效字体家族】重建字号档列表。
//   字号档 = 该家族实际提供的字号(不同 SD 字体带的档不同, 14/16/18 各不相同)。
//   触发点: ①构造时一次; ②字体 tab 换字体后(否则字号页仍是【旧家族】的档,
//   用户在新字体下选了旧家族的字号 → loadFamily 吸附到别的档, 表现为"字号选不中")。
//   家族口径走 effSdFontFamily(): 本书已选字体 → 本书家族; 否则 → 全局家族。
void TextSettingsPanelActivity::rebuildSizes() {
  sizes_ = readerFontPointSizes(fontRegistry_, SETTINGS.effSdFontFamily());
  sizes_.erase(std::remove_if(sizes_.begin(), sizes_.end(), [](uint8_t pt) { return pt < 14; }), sizes_.end());
  // 极端护栏: 字族只装了 12pt 文件时过滤后为空 → 补 14 档(选中时 loadFamily 内部
  // findNearestSize 自动吸附到实际存在的最近文件, 不会失败)。
  if (sizes_.empty()) {
    sizes_.push_back(14);
  }
  const int rows = rowCount();
  if (rows > 0 && cursor_ > rows - 1) cursor_ = rows - 1;
}

void TextSettingsPanelActivity::onEnter() {
  Activity::onEnter();
  // 只清一次转场残影; 不动白刷周期(继承拉起方阅读菜单页的 1000000 设定, 与菜单→书签页同范式)。
  renderer.forceSoftClearNext();
  // [v8 字体 tab] 卡就绪才启动全卡 .font 分片扫描(无卡仅显示占位行, 功能照常)。
  if (Storage.ready()) {
    startFontScan();
  }
  requestUpdate();
}

TextSettingsPanelActivity::Geometry TextSettingsPanelActivity::computeGeometry() const {
  Geometry g;
  const auto metrics = UITheme::getInstance().getMetrics();
  const Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  g.screenWidth = renderer.getScreenWidth();
  g.contentLeft = screen.x + metrics.contentSidePadding;
  g.contentWidth = screen.width - 2 * metrics.contentSidePadding;
  // 标题带 = GUI.drawHeader(设置页/书签页同款, topPadding + headerHeight); 内容从其下开始。
  g.previewTop = screen.y + metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  // 预览框高: [v7] 140→126 —— 底部提示并成一行后仍要保住布局 tab 7 行全可见, 预览区让 14px。
  g.previewHeight = 126;
  g.tabTop = g.previewTop + g.previewHeight + metrics.verticalSpacing;
  g.tabHeight = metrics.tabBarHeight;  // GUI.drawTabBar 同款高度
  g.listTop = g.tabTop + g.tabHeight + metrics.verticalSpacing;
  // 行高: [2026-11-28 用户指令] 四 tab 统一 52(布局/样式页对齐字号页的上下内边距与行间隙)。
  //   历史: v7 时 50 会吞掉布局 tab 第 7 行(红线 42); 词间距行删除后布局页仅 6 行,
  //   6×52=312px 在列表区可用高(≈421px)内整页可见, 且列表滚动已兜底真超屏场景。
  g.rowPitch = rowPitchForTab();
  // [2026-11-28 滚动] 列表绘制下界 = 按钮提示条上沿 - 4(与 paint 列表循环旧口径一致,
  //   收进 Geometry 让 loop() 的可视行数计算/翻页钳制与 paint 共用同一份值)。
  g.listBottom = screen.y + screen.height - metrics.buttonHintsHeight - 4;
  return g;
}

// [2026-11-28 滚动] 当前 tab 视口可完整容纳的行数。几何统一取自 computeGeometry()(paint
//   与 loop 共用), 行高为当前 tab 的 rowPitch —— 字号页 52 / 其余 42 的差异自动被吸收。
int TextSettingsPanelActivity::visibleListRows(const Geometry& g) const {
  const int h = g.listBottom - g.listTop;
  if (g.rowPitch <= 0 || h <= 0) return 1;
  const int vis = h / g.rowPitch;
  return (vis < 1) ? 1 : vis;
}

// [2026-11-28 滚动] 把视口偏移钳回"光标行可见"。行数 ≤ 可视行数时 maxOff=0 → 偏移恒 0,
//   几何与旧版(整列直绘)完全一致; 只有真超屏的 tab(字体/字号)才产生滚动。
void TextSettingsPanelActivity::followCursor() {
  const Geometry g = computeGeometry();
  const int vis = visibleListRows(g);
  const int rows = rowCount();
  int maxOff = rows - vis;
  if (maxOff < 0) maxOff = 0;
  if (listScrollOffset_ > maxOff) listScrollOffset_ = maxOff;
  if (listScrollOffset_ < 0) listScrollOffset_ = 0;
  if (cursor_ < listScrollOffset_) listScrollOffset_ = cursor_;                 // 光标滚出视口上沿 → 上移视口
  if (cursor_ >= listScrollOffset_ + vis) listScrollOffset_ = cursor_ - vis + 1;  // 滚出下沿 → 下移视口
}

int TextSettingsPanelActivity::rowCount() const {
  switch (activeTab_) {
    case TAB_FONT:
      // 扫描中且尚无条目 → 单行占位(STR_SCANNING); 否则 = 条目数(含"跟随全局"条目 0)。
      return (fontScanning_ && fontEntries_.empty()) ? 1 : static_cast<int>(fontEntries_.size());
    case TAB_SIZE:
      return static_cast<int>(sizes_.size());
    case TAB_LAYOUT:
      return kLayoutRows;
    case TAB_STYLE:
      return kStyleRows;
    default:
      return 0;
  }
}

int TextSettingsPanelActivity::rowPitchForTab() const {
  // [2026-11-28 用户指令] 四个 tab 行距统一 52: 布局/样式页的上下内边距与行间隙对齐
  //   字号页(52), 全面板视觉一致。空间核查(Lyra): 列表区可用高 ≈421px, 布局页 6 行 ×
  //   52 = 312px 仍整页全可见; 旧"布局页 42 是 7 行红线"已失效(词间距行删除后仅 6 行,
  //   且列表滚动已实现, 真超屏会自动滚不吞行)。
  return kSizeRowPitch;
}

// [2026-11-26 懒建档·用户指令"每本书独立, 没配置的书按默认"] 实现。
//   本书会话中首次修改时把"默认配置"落成本书档案(active=true), 之后所有修改走本书记录。
//   幂等: 已激活(bookMode()==true)或非本书会话(全局设置页路径)时零动作。
//   种子 = dataFromDefaults(注册表): 与"书没有记录时的默认配置"完全同源(而不是照抄全局
//   —— 照抄全局会把全局的字号/边距带进本书, 又是串书的一种形态)。
//   注: 正常路径下这里几乎不会执行 —— 阅读器 onEnter 已经把默认配置套进 SETTINGS.bookStyle。
void TextSettingsPanelActivity::ensureBookRecord() {
  if (!inBookSession() || bookMode()) return;
  BookStylePref::applyToOverride(*bookStyle_, BookStylePref::dataFromDefaults(fontRegistry_));
  bookStyle_->active = true;
  LOG_INF("TPanel", "Book style record created (seed=defaults): %s", bookCachePath_.c_str());
}

const char* TextSettingsPanelActivity::getItemValue(const int row) {
  if (activeTab_ == TAB_FONT) {
    // 字体行: 右侧 = 选中标记/文件缺失; 扫描占位行与未选中条目 = 空。
    if (fontScanning_ && fontEntries_.empty()) return "";
    if (row < 0 || row >= static_cast<int>(fontEntries_.size())) return "";
    const FontEntry& e = fontEntries_[row];
    if (e.missing) return tr(STR_FILE_MISSING);
    return isFontEntrySelected(e) ? tr(STR_SELECTED) : "";
  }
  if (activeTab_ == TAB_STYLE) {
    // 样式行: 开/关(STR_STATE_ON/OFF 全局键, 主设置页同款文案)。tr() 是宏不收三目, 走 I18N.get。
    const bool on = (row == 0) ? (pendingFocus_ != 0) : (pendingHyph_ != 0);
    valueBuf_ = I18N.get(on ? StrId::STR_STATE_ON : StrId::STR_STATE_OFF);
    return valueBuf_.c_str();
  }
  if (activeTab_ == TAB_SIZE) {
    // 字号行: 当前生效字号右侧显示"已选择", 其余无值。
    //   [兼容] 存储字号可能不在当前家族列表里(sizes_ 无匹配行) → 标记落在
    //   snapToNearestPointSize 吸附后的实际生效档位(与渲染 getReaderFontId 同口径)。
    //   [2026-11-26] 取【生效值】(effFontPointSize: 本书档案激活 → 本书字号, 否则全局),
    //   旧写法 bookMode() ? bookStyle_->fontPointSize : SETTINGS.fontPointSize 与本口径
    //   等价, 但统一走 eff* 避免两处口径漂移(真机: 标记与光标不在同一档)。
    const uint8_t effective =
        snapToNearestPointSize(sizes_.data(), sizes_.size(), SETTINGS.effFontPointSize());
    if (row >= 0 && row < static_cast<int>(sizes_.size()) && sizes_[row] == effective) {
      return tr(STR_SELECTED);
    }
    return "";
  }
  switch (row) {
    case kRowLineSpacing:
      // 行距档标签(7 档倍数; 越界回落默认档 1.0)。
      return I18N.get(kLineSpacingIds[pendingLineSpacing_ < kLineSpacingLevels ? pendingLineSpacing_ : 0]);
    case kRowLetterSpacing:
      valueBuf_ = std::to_string(kLetterSpacingPx[pendingLetterSpacing_]) + "px";
      return valueBuf_.c_str();
    case kRowParaSpacing:
      // [2026-11-26 v7.2 段间距三档复活] 0 紧凑(无额外) / 1 标准(段尾+半行) / 2 宽松(段尾+全行)。
      //   标签复用旧 TXT 菜单的 紧凑/标准/宽松 键; clamp 防越界。
      return I18N.get(kParaSpacingIds[pendingParaSpacing_ <= 2 ? pendingParaSpacing_ : 1]);
    case kRowIndent:
      valueBuf_ = std::to_string(kIndentChars[pendingIndent_]);
      return valueBuf_.c_str();
    case kRowAlignment:
      return I18N.get(kAlignIds[alignmentToIndex(pendingAlignment_)]);
    case kRowMargin:
      valueBuf_ = std::to_string(pendingMargin_);
      return valueBuf_.c_str();
    default:
      return "";
  }
}

void TextSettingsPanelActivity::paintUnderlyingContent() {
  renderer.clearScreen();
  const auto metrics = UITheme::getInstance().getMetrics();
  const Geometry g = computeGeometry();  // [2026-11-28 滚动] 屏幕安全区收进 Geometry(listBottom), 不再单取

  // --- 标题栏(设置页/书签页同款 GUI.drawHeader, 用户要求与其它页标题一致) ---
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, g.screenWidth, metrics.headerHeight},
                 tr(STR_TEXT_SETTINGS));

  // --- 预览区(描边框 + 阅读引擎排版样例 + 底部参数小注) ---
  // [2026-11-26 v7 用户指令] 预览改走阅读引擎(ParsedText, 设置页预览同款): 行距/词间距/
  //   字间距/段落缩进/对齐/页边距全部真实体现(旧自绘两行只反映行距+边距)。样例连排两遍
  //   成一段: 首行缩进/折行/两端对齐均可见; 行高乘行距档系数 → 行距真实体现; 装不下的
  //   行静默跳过, 绝不溢出相框。
  renderer.drawRect(g.contentLeft, g.previewTop, g.contentWidth, g.previewHeight, true);
  // 当前生效字号解析字体(字号选中即生效, SD 实例已换装 → 预览真变化)。
  const int previewFontId = SETTINGS.getReaderFontId();
  // 行距系数: 与正文同源(暂存档位 → lineCompressionForLevel 统一公式, 默认档 = 1.0)。
  const float lineMult = CrossPointSettings::lineCompressionForLevel(pendingLineSpacing_);
  const int lineH = renderer.getLineHeight(previewFontId, lineMult);
  const int previewPadX = kMarginMin + pendingMargin_;  // 页边距效果可见(两边内缩随暂存边距)
  const int previewTextW = g.contentWidth - 2 * previewPadX;
  const int noteFont = UI_12_FONT_ID;
  valueBuf_ = std::string(tr(STR_PREVIEW)) + " " + std::to_string(SETTINGS.effFontPointSize()) + " pt";
  // [2026-11-26 修复"预览小注被框边裁掉"·真机截图] 小注含中文("预览")→ drawText 会把【整串】
  //   路由到 CJK 回退槽(14pt 中文字体, 比 UI_12 那一档高一截), 真实墨迹高必须按解析后的
  //   字体取(ascender-descender)。原先用 getLineHeight(=advanceY 行距, 不含降部、也不含
  //   回退槽的放大)预留高度并据此定位 y → 小注底边越出预览框被边框切掉
  //   (用户截图: "预览 18 pt" 下沿被裁)。改为: 解析实际字体 → 按墨迹盒高预留并定位。
  const int noteResolvedFont = renderer.resolveTextFontId(noteFont, valueBuf_.c_str());
  const int noteInkH = renderer.getFontInkHeight(noteResolvedFont);
  const int noteReserve = noteInkH + 4;  // 墨迹盒高 + 框内下沿留白
  const int previewAvailH = g.previewHeight - 10 - noteReserve;  // 框高-顶留白-小注区
  // [2026-11-27 修复"行距 1.75 预览全空"] 可见性判定改用【墨迹盒高】而非行距高:
  //   旧两道判定都拿 lineH(=行距高)当门槛 —— 大行距档(1.75)×大字号(16pt)时 lineH≈84px,
  //   previewAvailH 只剩 69px → ①外层 previewAvailH>=lineH 不成立整个预览排版直接跳过;
  //   ②就算进来, 回调里 y+lineH<=yLimit 也会把每一行都拒掉 → 预览整框空白(用户实测)。
  //   改为: 外层/逐行判定都用墨迹盒高(字实高, 16pt≈49px << 84px) —— 行距大时哪怕只
  //   放得下一行也要画出来; 行【进距】仍用真实 lineH(行距效果真实体现, 大行距时第二行
  //   自然被挤到框外裁掉)。墨迹底 <= yLimit(框底-小注区) 保证不压小注。
  const int previewInkH = renderer.getFontInkHeight(previewFontId);
  if (previewTextW > 60 && previewAvailH >= previewInkH && previewInkH > 0) {
    BlockStyle pStyle;
    pStyle.alignment = kAlignCss[alignmentToIndex(pendingAlignment_)];
    pStyle.textAlignDefined = true;  // 用户档位直取, RTL 由引擎自动检测
    // [2026-11-28 样式开关接入预览] 此前恒传 false → 预览永远看不到"专注阅读/断句"的效果。
    //   现把面板暂存的两项传入(与退出后的生效口径一致, EPUB 引擎消费):
    //   断句在预览中可见(音节拆词不依赖字重); 专注阅读的前缀加粗需字体有真粗体变体才可见
    //   (SD 单字重字体 BOLD 会被回退成 REGULAR —— TXT 正文侧已用伪粗体解决, EPUB/预览侧待后续)。
    //   预览断句需要语言规则: TXT 路径 onEnter 只在"断句已开"时挂英文, 面板里刚打开开关
    //   (尚未提交)的场景 onEnter 没挂过 → 这里按暂存值补挂(全局静态缓存, EPUB 进书会覆盖)。
    if (pendingHyph_ != 0) {
      Hyphenator::setPreferredLanguage("en");
    }
    ParsedText parsed(false, pendingHyph_ != 0, pendingFocus_ != 0, pStyle);
    // 暂存档位 → 引擎注入(与退出后正文完全同口径): 字间距 px / 缩进字符数。
    //   词间距已按用户指令移除 → 恒传中性 100(= 不缩放空格宽), 引擎侧 applyWordSpacing
    //   遇 100 直接返回原宽, 零开销。
    parsed.setTypographySettings(kLetterSpacingPx[pendingLetterSpacing_], 100,
                                 kIndentChars[pendingIndent_]);
    std::string sample = tr(STR_PREVIEW_TEXT);
    sample += ' ';
    sample += tr(STR_PREVIEW_TEXT);  // 连排两遍(中间补空格, 防两遍首尾词粘连成一个 token)
    // [2026-11-28 修复"英文样例预览裁剩几个词"] 整句一次 addWord 对英文样例是错的:
    //   ParsedText 的 addWord 只自拆 CJK 单字 token, 【不会按空格拆分非 CJK 文本】——
    //   英文整句会变成一个巨型"词", 专注阅读把它当一词取前 9 字符加粗、断句在词内硬拆,
    //   行数暴增预览框只装得下头一两行 → 表现为"预览被裁剩几个英文"。
    //   中文样例侥幸正常纯因 CJK 分支逐字拆。修法与老设置页预览(TextSettingsPreview.cpp:44
    //   "Feed one space-separated word at a time")及 EPUB 解析器喂词口径完全一致:
    //   按空格拆词逐个 addWord, 词间空隙由引擎的词距机制自动处理。
    {
      std::string word;
      for (const char* p = sample.c_str();; p++) {
        if (*p == ' ' || *p == '\0') {
          if (!word.empty()) {
            parsed.addWord(word, EpdFontFamily::REGULAR);
            word.clear();
          }
          if (*p == '\0') break;
        } else {
          word.push_back(*p);
        }
      }
    }
    int y = g.previewTop + 10;
    const int yLimit = g.previewTop + 10 + previewAvailH;
    parsed.layoutAndExtractLines(
        renderer, previewFontId, static_cast<uint16_t>(previewTextW),
        [&](std::shared_ptr<TextBlock> line) {
          if (y + previewInkH <= yLimit) {  // 墨迹底进框才画(见上方 2026-11-27 修复注释)
            line->render(renderer, previewFontId, g.contentLeft + previewPadX, y);
          }
          y += lineH;
        });
  }
  // 底部参数小注(UI 小字号): 字号 + "预览", 让"预览随各项变化"有数字锚点。
  //   y = 框底 - 小注预留区: 墨迹底边(y + 墨迹盒高)恰好落在框内 4px 处, 不再被框边裁。
  renderer.drawText(noteFont, g.contentLeft + 8, g.previewTop + g.previewHeight - noteReserve, valueBuf_.c_str());

  // --- 标签栏(四 tab 等分屏宽自绘; [v8 用户指令"四个平均分那一行的宽度"] GUI.drawTabBar 是
  //     文字宽+固定间距的流式排布, 标签长短不一会挤偏/溢出, 故按 kTabCount 等分居中自绘。
  //     样式沿用 drawTabBar 同款: 选中 = BOLD + 文字下方 2px 下划线, 非选中 = REGULAR 黑字) ---
  {
    const int tabW = g.screenWidth / kTabCount;
    const int labelH = renderer.getLineHeight(UI_12_FONT_ID);
    const char* tabLabels[kTabCount] = {I18N.get(StrId::STR_FONT), I18N.get(StrId::STR_SIZE),
                                        I18N.get(StrId::STR_LAYOUT), I18N.get(StrId::STR_STYLE)};
    for (uint8_t t = 0; t < kTabCount; ++t) {
      const bool sel = (t == activeTab_);
      const int lw = renderer.getTextWidth(UI_12_FONT_ID, tabLabels[t],
                                           sel ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
      const int tx = t * tabW + (tabW - lw) / 2;  // 等分格内水平居中
      // [v10 两级导航] 两种高亮语言:
      //   一级菜单层(光标在 tab 上) = 反白圆角块 + 白字(与二级列表的行光标同语言, 一眼分清层);
      //   二级列表层(光标在选项行上) = 选中 tab 仍是 BOLD + 下划线(drawTabBar 同款)。
      if (sel && !navInList_) {
        renderer.fillRoundedRect(t * tabW + 4, g.tabTop, tabW - 8, g.tabHeight, 6, Color::Black);
      } else if (sel) {
        renderer.fillRect(tx, g.tabTop + labelH + 4, lw, 2);  // 选中下划线(drawTabBar 同款 2px)
      }
      renderer.drawText(UI_12_FONT_ID, tx, g.tabTop, tabLabels[t], !(sel && !navInList_),
                        sel ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
    }
  }

  // --- 选项列表(行高 rowPitch; 右侧当前值; 段间距行 [v7.2] 起画三档值文本) ---
  //   [v10 两级导航] 行光标(圆角黑框+反白)只在【二级列表层】画: 一级菜单层光标在 tab 上,
  //   列表区只作"这一页里有什么"的预览(选中标记等右侧值照常显示)。
  //   [2026-11-28 滚动·用户指令"字体列表超出可展示高度加滚动"] 列表改视口切片: 只画
  //   [listScrollOffset_, +可视行数) 的行, 行数装得下时偏移恒 0(几何与旧版一致);
  //   超屏时右内缘画滚动条(1px 轨道 + 4px 滑块, 比例定位)。行号 i 用真实行号
  //   (label/value 都按它取), 绘制 y 按视口内序号算 —— 与 loop() 触摸映射同口径。
  const int rows = rowCount();
  const int itemFont = NOTOSANS_14_FONT_ID;
  // [v10 用户指令"底下的提示词去掉"] 原"左右键:一级菜单 · 上下键:二级菜单"提示行已删
  //   → 列表行绘制下界直接用 buttonHints 上沿(比原来多出提示行那一条空间)。
  //   [2026-11-28 滚动] 下界收进 Geometry(g.listBottom), loop() 触摸/翻页共用同一份值。
  const int listBottom = g.listBottom;
  const int visRows = visibleListRows(g);
  {
    int maxOff = rows - visRows;
    if (maxOff < 0) maxOff = 0;
    if (listScrollOffset_ > maxOff) listScrollOffset_ = maxOff;  // 扫描中行数变化/切页后自愈钳制
    if (listScrollOffset_ < 0) listScrollOffset_ = 0;
  }
  const int firstRow = listScrollOffset_;
  const int lastRow = std::min(rows, firstRow + visRows);
  for (int i = firstRow; i < lastRow; ++i) {
    const int visIdx = i - firstRow;                   // 视口内序号(定绘制 y)
    const int itemY = g.listTop + visIdx * g.rowPitch;
    const bool selected = navInList_ && (i == cursor_);
    if (selected) {
      renderer.fillRoundedRect(g.contentLeft, itemY, g.contentWidth, g.rowPitch - 8, 10, Color::Black);
    }
    const bool blackInk = !selected;
    // 行标签。
    const char* label = nullptr;
    if (activeTab_ == TAB_FONT) {
      if (fontScanning_ && fontEntries_.empty()) {
        label = tr(STR_SCANNING);  // 扫描中且尚无条目 → 单行占位
      } else {
        // [2026-11-26 并发口径] 与渲染互斥: 扫描任务(fontScanTick)会 push_back/sort 重排 vector。
        //   名字拷入 valueBuf_(成员缓冲, 扫描线程不碰) —— 锁释放后 drawText 仍安全。
        std::lock_guard<std::mutex> lock(fontEntriesMutex_);
        if (i >= 0 && i < static_cast<int>(fontEntries_.size())) {
          valueBuf_ = fontEntries_[i].name;
          label = valueBuf_.c_str();
        } else {
          label = "";
        }
      }
    } else if (activeTab_ == TAB_SIZE) {
      valueBuf_.clear();
      valueBuf_ += std::to_string(sizes_[i]);
      valueBuf_ += " pt";
      label = valueBuf_.c_str();
    } else if (activeTab_ == TAB_LAYOUT) {
      static constexpr StrId kLayoutIds[kLayoutRows] = {
          StrId::STR_LINE_SPACING, StrId::STR_LETTER_SPACING, StrId::STR_EXTRA_SPACING,
          StrId::STR_PARA_INDENT,  StrId::STR_ALIGNMENT,    StrId::STR_SCREEN_MARGIN};
      label = I18N.get(kLayoutIds[i]);  // tr() 是宏(StrId::id), 变量下标须经 I18N.get
    } else {  // TAB_STYLE
      static constexpr StrId kStyleIds[kStyleRows] = {StrId::STR_FOCUS_READING, StrId::STR_HYPHENATION};
      label = I18N.get(kStyleIds[i]);
    }
    const int textY = itemY + (g.rowPitch - 8 - renderer.getLineHeight(itemFont)) / 2;
    renderer.drawText(itemFont, g.contentLeft + 10, textY, label, blackInk, EpdFontFamily::REGULAR);

    // 行右侧: 当前值文本([v7.2] 段间距行与其他行同款, 复选框绘制已删)。
    {
      const char* value = getItemValue(i);
      if (value != nullptr && value[0] != '\0') {
        const int vw = renderer.getTextWidth(itemFont, value, EpdFontFamily::REGULAR);
        renderer.drawText(itemFont, g.contentLeft + g.contentWidth - 12 - vw, textY, value, blackInk,
                          EpdFontFamily::REGULAR);
      }
    }
  }
  // [2026-11-28 滚动] 滚动条: 只在真超屏时画。轨道 = 列表区右内缘 1px 竖线; 滑块 = 4px 宽,
  //   高度按 可视/总数 比例, y 按偏移比例定位。右内缘 -6..-2 与行值文本(止于 -12)不重叠。
  if (rows > visRows) {
    const int trackX = g.contentLeft + g.contentWidth - 2;
    const int trackTop = g.listTop;
    const int trackH = listBottom - g.listTop;
    if (trackH > 0) {
      renderer.fillRect(trackX, trackTop, 1, trackH);  // 轨道(右内缘 1px 竖线)
      int thumbH = trackH * visRows / rows;
      if (thumbH < 12) thumbH = 12;                    // 滑块最小可见高
      if (thumbH > trackH) thumbH = trackH;
      const int thumbY = trackTop + (trackH - thumbH) * listScrollOffset_ / (rows - visRows);
      renderer.fillRect(trackX - 3, thumbY, 4, thumbH);  // 滑块(压在轨道上, 同 OptionPopup 语言)
    }
  }

  // --- 底部按键提示(槽位=Back/Confirm/Left/Right 四键; 上下键移光标无槽位提示) ---
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void TextSettingsPanelActivity::render(RenderLock&&) {
  paintUnderlyingContent();
  // 行距弹窗激活期: 弹窗自管"盖底层重画 + 推屏"(设置页 TextSettingsActivity 同款), 提前返回。
  if (optionPopup_.processRender(renderer, mappedInput)) return;
  renderer.displayBuffer();
}

void TextSettingsPanelActivity::activateCursorRow(const int row) {
  if (row < 0 || row >= rowCount()) return;
  if (activeTab_ == TAB_FONT) {
    // 字体行: 选中立即应用(写 sidecar + RAM 覆盖 + ensureLoaded 换装), 预览即时换字体。
    applyFontEntry(row);
    return;
  }
  if (activeTab_ == TAB_STYLE) {
    // 样式行: 开/关切换(暂存, 退出 diff 回写; spec 字段 → SCT 校验自动失效重建)。
    if (row == 0) {
      pendingFocus_ = pendingFocus_ ? 0 : 1;
    } else {
      pendingHyph_ = pendingHyph_ ? 0 : 1;
    }
    requestUpdate();
    return;
  }
  if (activeTab_ == TAB_SIZE) {
    // 字号行: 选中即生效(设置页 TextSettingsActivity::applySize 同款)。
    //   SD 字体下 resolveFontId 忽略字号参数(manager 只装一个实例), 必须 ensureLoaded 换装
    //   新字号实例, 预览/退出后的正文才会真变化。RenderLock 防 render 任务并发读被释放的
    //   旧实例(设置页 applySize 注释同款防崩溃)。内存为"先释放旧再载新"顺序换, 无双份。
    const uint8_t pt = sizes_[row];
    // [2026-11-26 本书样式] 字号写目标: 本书会话 → 本书记录(懒建档后直写, ensureLoaded 按
    //   effPt 换装, 提交时随整套写回 sidecar), 全局设置路径 → SETTINGS(提交落盘 NVS)。
    //   [2026-11-26 懒建档] 无 sidecar 的书首次改字号也必须建档, 绝不写全局 —— 否则改了
    //   这本书的字号会串到别的书(真机实证: EPUB 改 18 → NVS 被污染 → TXT 跟着变)。
    //   仅当"确实要改"时才建档: 选中原字号(与生效值相同)不该凭空产生一本书的档案。
    const bool bookSession = inBookSession();
    const uint8_t curPt = bookSession ? (bookMode() ? bookStyle_->fontPointSize : SETTINGS.fontPointSize)
                                      : SETTINGS.fontPointSize;
    if (pt != curPt) {
      if (bookSession) ensureBookRecord();  // 建档(种子=全局)后 target 必为本书记录
      uint8_t& targetPt = bookSession ? bookStyle_->fontPointSize : SETTINGS.fontPointSize;
      targetPt = pt;
      sizeChanged_ = true;
      {
        RenderLock lock;
        sdFontSystem.ensureLoaded(renderer);
      }
    }
    requestUpdate();
    return;
  }
  switch (row) {
    case kRowLineSpacing: {
      // 行距 7 档倍数弹窗(截图交互; 设置页 OptionPopup 同组件)。选中后写暂存, 退出 diff 回写。
      const int cur = (pendingLineSpacing_ < kLineSpacingLevels) ? pendingLineSpacing_ : 0;
      optionPopup_.show(StrId::STR_LINE_SPACING, kLineSpacingIds, kLineSpacingLevels, cur,
                        [this](int idx) {
                          pendingLineSpacing_ = static_cast<uint8_t>(idx);
                          requestUpdate();
                        });
      break;
    }
    case kRowLetterSpacing:
      // 字间距 5 档循环(0px→1px→…→4px→0px→…)。
      pendingLetterSpacing_ = static_cast<uint8_t>((pendingLetterSpacing_ + 1) % kLetterSpacingLevels);
      break;
    case kRowParaSpacing:
      // [v7.2] 复选框 → 三档循环(紧凑→标准→宽松→…)。
      pendingParaSpacing_ = static_cast<uint8_t>((pendingParaSpacing_ + 1) % 3);
      break;
    case kRowIndent:
      // 段落缩进 5 档循环(0→2→4(默认)→6→8→…)。
      pendingIndent_ = static_cast<uint8_t>((pendingIndent_ + 1) % kIndentLevels);
      break;
    case kRowAlignment: {
      // 对齐三项循环(截断+对齐→右→左→…; 与设置页同口径)。
      const int next = (alignmentToIndex(pendingAlignment_) + 1) % kAlignChoiceCount;
      pendingAlignment_ = static_cast<uint8_t>(kAlignValues[next]);
      break;
    }
    case kRowMargin:
      pendingMargin_ = nextMargin(pendingMargin_);
      break;
    default:
      return;
  }
  requestUpdate();  // 只重画列表值+预览(一次软刷, 无整章重排)
}

void TextSettingsPanelActivity::switchTab(const int direction) {
  // [v8] 四 tab 环绕(字体→字号→布局→样式→字体); direction ±1。
  activeTab_ = static_cast<Tab>((static_cast<int>(activeTab_) + direction + kTabCount) % kTabCount);
  // [v4] 光标恒在选项行上: 切 tab 后钳到新列表末行内(尽量保持相对位置)。
  if (cursor_ > rowCount() - 1) cursor_ = rowCount() - 1;
  listScrollOffset_ = 0;  // [2026-11-28 滚动] 换 tab 重置视口(从首行看起, 行数少的 tab 本就不滚)
  followCursor();         // 光标落在视口外(新 tab 行少/行高更大)时上移视口, 选中行必可见
  requestUpdate();
}

void TextSettingsPanelActivity::moveCursor(const int delta) {
  // [v10 两级导航] 二级列表层: 选项间移动(左/右/上/下四键同语义), 环绕(末项→首项/首项→末项)。
  cursor_ = (delta > 0) ? ButtonNavigator::nextIndex(cursor_, rowCount())
                        : ButtonNavigator::previousIndex(cursor_, rowCount());
  followCursor();  // [2026-11-28 滚动] 光标滚出视口时自动跟随(不超屏时零动作)
  requestUpdate();
}

void TextSettingsPanelActivity::navMove(const int delta) {
  // [v10 两级导航·用户指令] 四方向键统一入口:
  //   一级菜单层 → 移动 tab 光标(switchTab); 二级列表层 → 移动选项光标(moveCursor)。
  //   上 = 左(-1), 下 = 右(+1) —— 两层同规则。
  if (navInList_) {
    moveCursor(delta);
  } else {
    switchTab(delta);
  }
}

void TextSettingsPanelActivity::commitAndClose() {
  // 字号已即时生效(sizeChanged_); 版式 6 项逐项 diff: 任一变化 → 回写+落盘+回传 layoutChanged。
  // [2026-11-26 本书样式] 回写目标: 本书会话 → 本书记录(BOOKSTYLE_RAM) + 整套写回 sidecar
  //   (绝不写全局/不落盘 NVS); 全局设置路径 → SETTINGS + saveToFile(既有行为)。
  //   [2026-11-26 懒建档·用户指令"每本书独立"] ①先按【当前生效值】做 diff: 本书档案已存在
  //   → 本书记录; 否则 → 全局值(=懒建档的种子, 二者等价)。②只有【真的有变化】才建档:
  //   什么都没改不该凭空产生一本书的档案(日志噪声 + 白占一份 sidecar)。
  //   ③本书会话的回写一律落本书记录 + bookstyle.bin(绝不碰全局/不落盘 NVS);
  //   全局设置路径 → SETTINGS + saveToFile(既有行为)。
  //   [真机实证] 旧实现(建档在前、diff 在后)会把无 sidecar 的书的版式改动写进全局 NVS
  //   → 串书(EPUB 改 18 → TXT 跟着变); 新实现先建档再回写, 且回写目标是本书记录。
  const bool hasRecord = bookMode();
  const uint8_t curLineSpacing = hasRecord ? bookStyle_->lineSpacingPct : SETTINGS.lineSpacingPct;
  const uint8_t curLetterSpacing = hasRecord ? bookStyle_->letterSpacingPx : SETTINGS.letterSpacingPx;
  const uint8_t curIndent = hasRecord ? bookStyle_->paraIndentChars : SETTINGS.paraIndentChars;
  const uint8_t curParaSpacing = hasRecord ? bookStyle_->extraParagraphSpacing : SETTINGS.extraParagraphSpacing;
  const uint8_t curAlignment = hasRecord ? bookStyle_->paragraphAlignment : SETTINGS.paragraphAlignment;
  const uint8_t curMargin = hasRecord ? bookStyle_->screenMargin : SETTINGS.screenMargin;
  const uint8_t curFocus = hasRecord ? static_cast<uint8_t>(bookStyle_->focusReadingEnabled ? 1 : 0)
                                     : static_cast<uint8_t>(SETTINGS.focusReadingEnabled != 0 ? 1 : 0);
  const uint8_t curHyph = hasRecord ? static_cast<uint8_t>(bookStyle_->hyphenationEnabled ? 1 : 0)
                                    : static_cast<uint8_t>(SETTINGS.hyphenationEnabled != 0 ? 1 : 0);

  // 逐项 diff(与生效值比; 字/缩进是档位索引 → 存储值后再比)。
  //   [2026-11-26 用户指令"文字设置里的布局的词间距不要了, 移除掉, 不要生效"] 词间距项已删
  //   → 不再参与 diff/回写, 引擎侧恒中性(空格宽不缩放)。
  const uint8_t letterPx = kLetterSpacingPx[pendingLetterSpacing_];
  const uint8_t indentChars = kIndentChars[pendingIndent_];
  const bool lineDiff = pendingLineSpacing_ != curLineSpacing;
  const bool letterDiff = letterPx != curLetterSpacing;    // 改变行宽占用 → 断行点变
  const bool indentDiff = indentChars != curIndent;        // 段首行可用宽变 → 断行点变
  const bool paraDiff = pendingParaSpacing_ != curParaSpacing;  // 段间距也进分页(行分布变)
  const bool alignDiff = pendingAlignment_ != curAlignment;
  const bool marginDiff = pendingMargin_ != curMargin;     // 边距变 → 视口变 → spec 重建
  const bool focusDiff = pendingFocus_ != curFocus;         // spec 字段 → SCT 校验自动失效
  const bool hyphDiff = pendingHyph_ != curHyph;            // spec 字段 → SCT 校验自动失效

  bool layoutChanged = sizeChanged_ || fontChanged_;
  bool anyChanged = sizeChanged_ || fontChanged_;
  if (lineDiff || letterDiff || indentDiff || paraDiff || alignDiff || marginDiff || focusDiff ||
      hyphDiff) {
    layoutChanged = true;
    anyChanged = true;
  }
  if (anyChanged) {
    // 有变化 → 本书会话建档(种子=全局: 没配置过的项按全局默认来), 再把变更写本书记录。
    const bool bookTarget = inBookSession();
    if (bookTarget) ensureBookRecord();
    uint8_t& lineSpacingTarget = bookTarget ? bookStyle_->lineSpacingPct : SETTINGS.lineSpacingPct;
    uint8_t& letterSpacingTarget = bookTarget ? bookStyle_->letterSpacingPx : SETTINGS.letterSpacingPx;
    uint8_t& indentTarget = bookTarget ? bookStyle_->paraIndentChars : SETTINGS.paraIndentChars;
    uint8_t& paraSpacingTarget = bookTarget ? bookStyle_->extraParagraphSpacing : SETTINGS.extraParagraphSpacing;
    uint8_t& alignmentTarget = bookTarget ? bookStyle_->paragraphAlignment : SETTINGS.paragraphAlignment;
    uint8_t& marginTarget = bookTarget ? bookStyle_->screenMargin : SETTINGS.screenMargin;
    uint8_t& focusTarget = bookTarget ? bookStyle_->focusReadingEnabled : SETTINGS.focusReadingEnabled;
    uint8_t& hyphTarget = bookTarget ? bookStyle_->hyphenationEnabled : SETTINGS.hyphenationEnabled;
    if (lineDiff) lineSpacingTarget = pendingLineSpacing_;
    if (letterDiff) letterSpacingTarget = letterPx;
    if (indentDiff) indentTarget = indentChars;
    if (paraDiff) paraSpacingTarget = pendingParaSpacing_;
    if (alignDiff) alignmentTarget = pendingAlignment_;
    if (marginDiff) marginTarget = pendingMargin_;
    if (focusDiff) focusTarget = pendingFocus_;
    if (hyphDiff) hyphTarget = pendingHyph_;
    if (bookTarget) {
      // 本书会话: 整套写回本书 bookstyle.bin sidecar(RAM 覆盖在 diff/懒建档时已更新)。
      //   spec 进 SCT 缓存校验, 阅读器回传 layoutChanged 触发重建即得新排版。
      BookStylePref::write(bookCachePath_, BookStylePref::dataFromOverride(*bookStyle_));
    } else {
      SETTINGS.saveToFile();  // 含 sizeChanged_ 时把已生效的字号落盘
    }
  }
  TextSettingsResult result;
  result.layoutChanged = layoutChanged;
  ActivityResult act;
  act.isCancelled = false;
  act.data = result;
  setResult(std::move(act));
  finish();
}

void TextSettingsPanelActivity::closeCancelled() {
  ActivityResult act;
  act.isCancelled = true;
  setResult(std::move(act));
  finish();
}

bool TextSettingsPanelActivity::handleHomeGesture() {
  commitAndClose();  // 主页手势视为"完成"(同 Back 语义: 应用退出)
  return true;
}

void TextSettingsPanelActivity::loop() {
  const Geometry g = computeGeometry();

  // --- -2) 字体 tab 全卡扫描分片: 每拍推进一步(≤25ms, 拍间回主循环喂狗), 完成→收尾重绘。
  //     放在最前: 扫描期间按键响应照常(下方各分支不受影响)。
  if (fontScanning_) {
    fontScanTick();
  }

  // --- -1) 行距弹窗激活期: 组件独占全部输入(触摸/按键/Back 关闭), 面板主体不响应 ---
  if (optionPopup_.isActive()) {
    optionPopup_.handleInput(mappedInput, [this] { requestUpdate(); });
    return;
  }

  // --- 0) Back 挂起提交: 按下沿已挂起 → 等 Back 松开, 在【释放帧】提交退出。
  //     释放沿被本页消费, pop 回阅读器后不会再看到它(防 handleBackNavigation 直接退出阅读)。
  if (pendingCommit_) {
    if (mappedInput.isPressed(MappedInputManager::Button::Back)) return;  // 仍按住, 等待
    pendingCommit_ = false;
    commitAndClose();
    return;
  }

  // --- 1) 标签栏触摸: 按下沿或抬起沿命中标签带即直切并进入该页列表(设置页
  //     tabIndexFromPoint 两沿同收同款)。[v8] 四 tab 按屏宽四等分命中; [v10] 触摸用户
  //     无"层"的概念, 点 tab 即视为要操作该页 → 直接置二级列表层。
  int tx = 0, ty = 0;
  if ((mappedInput.wasScreenTouchDown(tx, ty) || mappedInput.wasScreenTapped(tx, ty)) && ty >= g.tabTop &&
      ty < g.tabTop + g.tabHeight) {
    const int quarter = std::clamp(tx * kTabCount / g.screenWidth, 0, static_cast<int>(kTabCount) - 1);
    const uint8_t tappedTab = static_cast<uint8_t>(quarter);
    if (tappedTab != activeTab_) {
      activeTab_ = tappedTab;
      if (cursor_ > rowCount() - 1) cursor_ = rowCount() - 1;
      listScrollOffset_ = 0;  // [2026-11-28 滚动] 换 tab 重置视口(同 switchTab)
      followCursor();         // 选中行落在视口外时上移视口
      requestUpdate();
    }
    navInList_ = true;
    return;
  }

  // --- 2) 列表行 rowTouch(Down=按下移光标 / Tap=释放激活)。rowTouch 内部自管两沿
  //     (MappedInputManager.cpp:321-322), 不能包外层闸门否则释放帧被吞(Tap 永不触发)。
  //     [2026-11-28 滚动] rowTouch 返回的是【视口内】行号(y 相对 listTop / rowPitch),
  //     超屏滚动期须加上视口偏移才是真实行号(与 paint 的切片同口径, 命中不错位)。
  int row = cursor_;
  const auto hit =
      mappedInput.rowTouch(row, g.listTop, g.rowPitch, rowCount(), g.contentLeft,
                           g.contentLeft + g.contentWidth, g.rowPitch - 8);
  if (hit != MappedInputManager::RowTouch::None) {
    const int realRow = row + listScrollOffset_;
    if (hit == MappedInputManager::RowTouch::Down) {
      navInList_ = true;  // [v10] 触摸行 = 直接进入二级列表层(行光标随之可见)
      if (realRow >= 0 && realRow < rowCount() && cursor_ != realRow) {
        cursor_ = realRow;
        requestUpdate();
      }
      return;
    }
    // Tap: 释放激活(字体=立即应用 / 字号=选中即生效 / 行距=弹窗 / 样式=开关 / 其余=循环档)。
    navInList_ = true;
    if (realRow >= 0 && realRow < rowCount()) {
      cursor_ = realRow;
      activateCursorRow(realRow);
    }
    return;
  }

  // --- 3) 滑动(与按键同语义, 统一走 navMove): 一级层四向切 tab / 二级层四向移光标 ---
  //   [v8 用户指令] 内容跟手: 左滑(内容左移) = 看右边相邻 = +1; 右滑 = -1。
  //   [v10] 上/下滑也走 navMove(一级层=切 tab, 二级层=移光标), 与"上=左/下=右"同规则。
  //   [2026-11-28 滚动] 二级列表层且当前 tab 行数超屏时: 上/下滑改翻【整页视口】(光标随页
  //   移动并钳在行数内, 视口跟随), 不再逐行移光标 —— 长列表逐行滑等于没有滚动。
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Left) {
    navMove(+1);
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Right) {
    navMove(-1);
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down || swipe == MappedInputManager::SwipeDir::Up) {
    const int dir = (swipe == MappedInputManager::SwipeDir::Down) ? +1 : -1;
    const int vis = visibleListRows(g);
    if (navInList_ && rowCount() > vis) {
      // 翻页: 视口偏移与光标各移一整页, 各自钳制后视口再跟随光标(滑块/高亮始终可见)。
      listScrollOffset_ += dir * vis;
      cursor_ += dir * vis;
      if (cursor_ < 0) cursor_ = 0;
      if (cursor_ > rowCount() - 1) cursor_ = rowCount() - 1;
      followCursor();
      requestUpdate();
      return;
    }
    navMove(dir);  // 未超屏(或一级菜单层): 维持旧语义(移光标/切 tab)
    return;
  }

  // --- 4) 物理键【v10 两级导航·用户指令】---
  //     一级菜单层: 左/右/上/下 都在四个 tab 上移动(上=左, 下=右, 环绕); Confirm 进入二级。
  //     二级列表层: 左/右/上/下 都在选项间移动(上=左, 下=右, 环绕, 长按连续滚动); Confirm 激活。
  //     Back: 二级 → 退回一级; 一级 → 挂起提交退出(释放帧 commitAndClose, 防释放沿泄漏)。
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    if (navInList_) {
      navInList_ = false;  // 先退回一级菜单(tab 光标仍在原 tab 上)
      requestUpdate();
    } else {
      pendingCommit_ = true;  // 一级层再按返回才退出; 等释放帧再提交(防释放沿泄漏)
    }
    return;
  }
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    if (navInList_) {
      activateCursorRow(cursor_);
    } else {
      navInList_ = true;  // 进入当前 tab 的二级菜单(行光标保持原位, 已钳在行数内)
      followCursor();     // [2026-11-28 滚动] 光标若在视口外(切 tab 后未动过)先带进视口
      requestUpdate();
    }
    return;
  }
  // 四方向统一 navMove(一级层=切 tab / 二级层=移光标); press+continuous 二合一
  // (ButtonNavigator 现成 API) → 长按任意方向键都连续滚动。
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Left},
                                       [this] { navMove(-1); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Right},
                                       [this] { navMove(+1); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Up},
                                       [this] { navMove(-1); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Down},
                                       [this] { navMove(+1); });
}

// ===================== [v8 字体 tab] 全卡 .font 分片扫描与应用 =====================
// (移植自 MyFontsActivity 全卡扫描, 口径一致: 隐藏/系统目录跳过、32 条上限、深度 5、
//  25ms 分片、拍末喂狗、1s 节流重绘。区别: 无"简体中文"默认评分条目; 本书档案存在时
//  条目 0 = 「跟随全局」。)

// 【作用】开始全卡扫描: 根目录 + /.fonts 显式入栈(MyFontsActivity::startScan 同款)。
//   本书档案已存在时先放条目 0「跟随全局」(选中 = 删档案回落全局)。
void TextSettingsPanelActivity::startFontScan() {
  fontScanning_ = true;
  scanCapped_ = false;
  dirStack_.clear();
  dirStack_.push_back({"/", 0});
  dirStack_.push_back({"/.fonts", 1});
  curDirOpen_ = false;
  lastScanUiMs_ = millis();
  {
    std::lock_guard<std::mutex> lock(fontEntriesMutex_);
    if (bookMode()) {
      FontEntry follow;
      follow.isFollowGlobal = true;
      follow.name = tr(STR_BOOK_FONT_FOLLOW_GLOBAL);
      fontEntries_.push_back(std::move(follow));
    }
    // [2026-11-26 默认配置] 条目「简体中文」(注册表里的中文家族, 与 MyFontsActivity 同款):
    //   默认配置用的就是简体中文家族, 而它多半是 /fonts/<Family>/<Family>_14.cpfont 这种
    //   分档 .cpfont —— 全卡 .font 扫描【扫不到】它, 不加这一条则字体页看不到本书当前字体。
    //   家族名 = BookStylePref::resolveDefaultFamily(注册表): NotoSansSC 优先, 否则评分最高的
    //   中文家族; 显示名是文案「简体中文」, 真家族名另存 familyName(选中判定/建档用它)。
    scFamily_ = BookStylePref::resolveDefaultFamily(fontRegistry_);
    if (!scFamily_.empty()) {
      FontEntry sc;
      sc.name = tr(STR_FONT_SC_CHINESE);
      sc.familyName = scFamily_;
      // 路径: 优先 .font bundle(整包多字号), 否则取该家族第一个文件(.cpfont 单字号)。
      //   家族本身已在受管目录注册 → injectFamilyFromPath 会跳过注入, 路径只用于显示/匹配。
      if (const auto* info = fontRegistry_->findFamily(scFamily_)) {
        for (const auto& f : info->files) {
          if (f.isBundle) {
            sc.path = f.path;
            break;
          }
        }
        if (sc.path.empty() && !info->files.empty()) sc.path = info->files.front().path;
      }
      sc.missing = !sc.path.empty() && !Storage.exists(sc.path.c_str());
      fontEntries_.push_back(std::move(sc));
    }
  }
}

// 【作用】推进一个扫描分片(≤kScanTickBudgetMs): 每拍由 loop() 调用, 拍间回主循环喂狗。
void TextSettingsPanelActivity::fontScanTick() {
  const uint32_t start = millis();
  scanListDirty_ = false;
  while (millis() - start < kScanTickBudgetMs) {
    if (!curDirOpen_) {
      if (dirStack_.empty()) {
        finishFontScan();
        return;
      }
      DirTask t = dirStack_.back();
      dirStack_.pop_back();
      HalFile dir = Storage.open(t.path.c_str());
      if (!dir || !dir.isDirectory()) continue;  // 目录打不开(已删除/权限) → 静默跳过
      curDir_ = std::move(dir);
      curDirPath_ = std::move(t.path);
      curDirDepth_ = t.depth;
      curDirOpen_ = true;
      continue;
    }
    HalFile entry = curDir_.openNextFile();
    if (!entry) {
      curDir_.close();
      curDirOpen_ = false;
      continue;
    }
    char name[128];
    entry.getName(name, sizeof(name));
    const bool isDir = entry.isDirectory();
    entry.close();
    if (name[0] == '.' || name[0] == '_') continue;  // 隐藏/macOS 资源(._*)/系统目录
    if (isDir) {
      if (strcmp(name, "System Volume Information") == 0) continue;
      if (curDirDepth_ + 1 <= kMaxScanDepth) {
        dirStack_.push_back({joinPath(curDirPath_, name), curDirDepth_ + 1});
      }
      continue;
    }
    if (!endsWith(name, ".font")) continue;
    FontEntry e;
    e.name = stripFontExt(name);
    e.path = joinPath(curDirPath_, name);
    // 与「简体中文」条目同家族 → 跳过(同一家族只列一行: .font bundle 与 .cpfont 分档
    //   属同一家族, 已由「简体中文」条目代表)。
    if (!scFamily_.empty() && e.name == scFamily_) continue;
    e.familyName = e.name;
    bool capped = false;
    {
      // [并发口径] push_back 会重分配 vector —— 必须与渲染任务的读互斥(见 paint 字体分支)。
      std::lock_guard<std::mutex> lock(fontEntriesMutex_);
      if (static_cast<int>(fontEntries_.size()) >= kMaxScannedFonts) {
        capped = true;
      } else {
        fontEntries_.push_back(std::move(e));
      }
    }
    if (capped) {
      scanCapped_ = true;
      finishFontScan();
      return;
    }
    scanListDirty_ = true;
  }
  // 拍末喂狗(与 FontInstaller 长拷贝同口径, 双保险)。
  resetTaskWatchdogIfSubscribed();
  // 节流重绘: 本拍有新增且距上次推屏 ≥1s 才刷, 避免扫描期间 e-ink 狂闪。
  if (scanListDirty_) {
    const uint32_t now = millis();
    if (now - lastScanUiMs_ >= kScanUiIntervalMs) {
      lastScanUiMs_ = now;
      requestUpdate();
    }
  }
}

// 【作用】扫描收尾: 关句柄 + 清栈 + 按名排序 + missing 标记 + 重绘。
void TextSettingsPanelActivity::finishFontScan() {
  if (curDirOpen_) {
    curDir_.close();
    curDirOpen_ = false;
  }
  dirStack_.clear();
  fontScanning_ = false;
  {
    std::lock_guard<std::mutex> lock(fontEntriesMutex_);
    std::sort(fontEntries_.begin(), fontEntries_.end(),
              [](const FontEntry& a, const FontEntry& b) { return a.name < b.name; });
    for (auto& e : fontEntries_) {
      e.missing = !e.path.empty() && !Storage.exists(e.path.c_str());
    }
    if (cursor_ > rowCount() - 1) cursor_ = rowCount() - 1;
    LOG_INF("TPanel", "Font scan done: %u file(s)%s", static_cast<unsigned>(fontEntries_.size()),
            scanCapped_ ? " [capped]" : "");
  }
  requestUpdate();
}

// 【作用】字体条目选中判定。
//   [2026-11-26 本书样式·默认配置] 判定口径从"路径精确匹配"改成"家族名为主、路径为辅":
//   默认配置只记家族名(NotoSansSC)、路径留空(路径由注册表按家族名解析, 兼容 /fonts 与
//   /.fonts 两种位置)→ 必须能按家族名认出当前字体; 用户真挑了某个 .font 文件时, 路径
//   也要一致才算选中(同家族不同文件不重复标记)。
//   「跟随全局」= 本书记录存在但没指定字体(family 空) —— 本书覆盖的"跟随全局字体"态。
bool TextSettingsPanelActivity::isFontEntrySelected(const FontEntry& e) const {
  if (e.isFollowGlobal) {
    return SETTINGS.bookStyle.active && SETTINGS.bookStyle.family[0] == '\0';
  }
  if (!SETTINGS.bookStyle.active) return false;
  const std::string fam = e.familyName.empty() ? e.name : e.familyName;
  if (fam.empty() || SETTINGS.bookStyle.family[0] == '\0') return false;
  if (strcmp(fam.c_str(), SETTINGS.bookStyle.family) != 0) return false;
  if (SETTINGS.bookStyle.path[0] == '\0') return true;  // 只记家族名 → 按家族认
  return !e.path.empty() && strcmp(e.path.c_str(), SETTINGS.bookStyle.path) == 0;
}

// 【作用】立即应用一个字体条目(原 Book 模式 MyFontsActivity::applySelection 的整套语义):
//   跟随全局 = 只清记录里的字体字段(family/path 空 = 本书跟随全局字体)+ 落盘, 版式仍归本书;
//   扫描条目 = 组装整套 BookStylePref 记录(排版字段 = 已有本书档案否则默认配置)写 sidecar
//   + applyToOverride + active + injectFamilyFromPath + ensureLoaded —— 【绝不】碰全局设置/NVS。
//   fontChanged_ 置位 → commit 回传 layoutChanged → 阅读器 INDEXING + 重建(spec.fontId 变)。
void TextSettingsPanelActivity::applyFontEntry(const int idx) {
  if (idx < 0 || idx >= static_cast<int>(fontEntries_.size())) return;
  const FontEntry e = fontEntries_[idx];  // 拷贝: 下方 ensureLoaded/popup 流程中 vector 不动但拷贝更稳

  if (e.isFollowGlobal) {
    // [2026-11-26 默认配置·语义修正] 「跟随全局」= 本书【字体】跟随全局, 版式仍归本书。
    //   实现 = 记录里 family/path 清空(= 本书覆盖的"跟随全局字体"态, 见
    //   CrossPointSettings::effSdFontFamily 的两态口径), 并把记录落盘 → 下次进书仍是
    //   跟随全局, 而不是重新套用默认配置。
    //   旧实现是"删整份档案 + 清空覆盖" → 本书版式也一并退回全局, 且下次进书默认配置
    //   又回来, 与"跟随全局"的预期不符。
    if (SETTINGS.bookStyle.active && SETTINGS.bookStyle.family[0] == '\0') {
      return;  // 已是跟随态, 无动作
    }
    if (!SETTINGS.bookStyle.active) {
      // 防御: 本书覆盖未激活(理论上不会) → 先以默认配置建覆盖, 再清字体字段。
      BookStylePref::applyToOverride(SETTINGS.bookStyle, BookStylePref::dataFromDefaults(fontRegistry_));
      SETTINGS.bookStyle.active = true;
    }
    BookStylePref::Data d = BookStylePref::dataFromOverride(SETTINGS.bookStyle);
    d.family[0] = '\0';
    d.path[0] = '\0';
    BookStylePref::write(bookCachePath_, d);
    BookStylePref::applyToOverride(SETTINGS.bookStyle, d);
    SETTINGS.bookStyle.active = true;
    {
      RenderLock lock;
      sdFontSystem.ensureLoaded(renderer);
    }
    // [2026-11-26] 回落全局字体 → 字号档也要跟着回全局家族的档。
    rebuildSizes();
    fontChanged_ = true;
    LOG_INF("TPanel", "Book font follows global (%s)", bookCachePath_.c_str());
    requestUpdate();
    return;
  }

  if (e.missing) return;  // 文件缺失: 忽略(行右侧已标"文件缺失")

  // 家族名(显示名可能是文案「简体中文」, 真家族名在 familyName)。
  const std::string fam = e.familyName.empty() ? e.name : e.familyName;
  if (fam.empty()) return;
  // 已选中的字体再确认 = 无动作(家族相同, 且路径要么本书没记、要么与本书一致)。
  if (SETTINGS.bookStyle.active && strcmp(fam.c_str(), SETTINGS.bookStyle.family) == 0 &&
      (SETTINGS.bookStyle.path[0] == '\0' || e.path == SETTINGS.bookStyle.path)) {
    return;
  }

  // 组装整套记录: 排版字段 = 已有本书档案(激活态)否则当前全局快照; 字体字段 = 新选。
  //   [2026-11-26 懒建档统一] 种子逻辑收拢到 ensureBookRecord()(与字号/版式修改同源,
  //   "先选字体再改字号/先改字号再选字体"得到同一份档案)。
  ensureBookRecord();
  BookStylePref::Data d = bookMode() ? BookStylePref::dataFromOverride(SETTINGS.bookStyle)
                                     : BookStylePref::dataFromGlobals(SETTINGS);
  snprintf(d.family, sizeof(d.family), "%s", fam.c_str());
  snprintf(d.path, sizeof(d.path), "%s", e.path.c_str());
  BookStylePref::write(bookCachePath_, d);
  BookStylePref::applyToOverride(SETTINGS.bookStyle, d);
  SETTINGS.bookStyle.active = true;
  // 路径不在注册表时补注入虚拟家族(幂等), 与"我的字体"原地激活同链路; 本书模式下注册表
  // 指针只读 —— 注入走全局 sdFontSystem.registry()(与 applySelection 同源对象)。
  sdFontSystem.registry().injectFamilyFromPath(SETTINGS.bookStyle.family, SETTINGS.bookStyle.path);
  {
    RenderLock lock;
    sdFontSystem.ensureLoaded(renderer);
  }
  // [2026-11-26 修复"换字体后字号页还是旧家族的档"] 字号档列表必须跟着新家族重建,
  //   否则用户在字号页看到的还是上一个家族的档位, 选中的档新家族没有 → loadFamily 吸附
  //   到别的档 → 表现为"字号选不中/选了没反应"。
  rebuildSizes();
  fontChanged_ = true;
  LOG_INF("TPanel", "Book font applied: %s (%s)", fam.c_str(), e.path.c_str());
  requestUpdate();
}
