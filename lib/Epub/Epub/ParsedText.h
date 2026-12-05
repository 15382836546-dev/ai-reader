#pragma once

#include <EpdFontFamily.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "blocks/BlockStyle.h"
#include "blocks/TextBlock.h"

class GfxRenderer;

class ParsedText {
  std::vector<std::string> words;
  std::vector<EpdFontFamily::Style> wordStyles;
  std::vector<bool> wordContinues;      // true = word attaches to previous with no break
  std::vector<bool> wordNoSpaceBefore;  // true = may break before token, but no synthetic space when joined
  std::vector<bool> wordIsFocusSuffix;  // true = token is the regular tail of a focus bold-prefix split
  std::vector<std::string> rubyTexts;
  BlockStyle blockStyle;
  bool extraParagraphSpacing;
  bool hyphenationEnabled;
  bool focusReadingEnabled;
  bool isNaturalAlign;
  bool hasRtlWord;
  std::vector<std::string> reorderedWordsScratch;
  std::vector<EpdFontFamily::Style> reorderedStylesScratch;
  std::vector<uint16_t> reorderedWidthsScratch;
  std::vector<bool> reorderedContinuesScratch;
  std::vector<bool> reorderedNoSpaceBeforeScratch;
  std::vector<bool> reorderedFocusSuffixScratch;
  std::vector<uint16_t> visualOrderScratch;
  // [2026-10-27 OOM-budget] 堆预算拒绝旗标: token 数组/宽度表等"按内容比例增长"的大分配在
  // 预检(heap_caps largest/free)不过时置位, 后续 addWord/layout 全部空转, 由上层
  // (ChapterHtmlSlimParser → Section::buildSomeMore)按 OOM 优雅弃建。本工程 -fno-exceptions,
  // 任何绕过预检的 throwing new 都会直接 abort 重启 —— 此旗标是把"死"换成"优雅失败"的关键。
  bool oomFailure_ = false;
  // [2026-11-20 方案A-软刷] 段落首行是否已被排版消费。
  // 【为什么需要】软刷跨片续排把一个段落拆成多次 layoutAndExtractLines 调用, 而内部的
  //   computeLineBreaks/computeHyphenatedLineBreaks/extractLine 每次调用都把"本次第一行"
  //   (breakIndex==0)当段落首行, 套 textIndent 或默认缩进(getSpaceWidth*3, 中文正文常态) →
  //   片 2+ 的续行被错误缩进, 每个软刷周期多缩一次, 全书可见。此标志在本次调用产出了行
  //   (段落首行已被消费)后置位, 之后所有调用按"非首行"取缩进(=0)。
  // 【行为保证】普通一次性 makePages 布局(整段一次排完): 标志在产出首行后才置位且块随即
  //   销毁 → 行为零变化。跨片续排时, 被保留的最后一行在下一片重新参与断行,
  //   片间缩进状态与上一片断行时一致(非首行 = 全宽), 接缝不漂移。
  bool firstLineEmitted_ = false;
  // [2026-11-26 v6·EPUB 版式接入] 面板三项(词间距/字间距/段落缩进)经 spec→parser 注入。
  //   wordSpacingScalePct = 50+SETTINGS.wordSpacingPct(100=不缩放); paraIndentChars 255=哨兵
  //   (走旧逻辑 CSS textIndent/spaceWidth×3); letterSpacingPx 0=关闭。
  uint8_t letterSpacingPx_ = 0;
  uint8_t wordSpacingScalePct_ = 100;
  uint8_t paraIndentChars_ = 255;

  int resolveFirstLineIndent(bool isFirstLine, const GfxRenderer& renderer, int fontId) const;
  // 词间距缩放后的空格 advance(词间距引擎注入点; kerning 不缩放)。
  int scaledSpaceAdvance(const GfxRenderer& renderer, int fontId, uint32_t prevCp, uint32_t nextCp,
                         EpdFontFamily::Style style) const;
  std::vector<size_t> computeLineBreaks(const GfxRenderer& renderer, int fontId, int pageWidth,
                                        std::vector<uint16_t>& wordWidths, std::vector<bool>& continuesVec,
                                        std::vector<bool>& noSpaceBeforeVec);
  std::vector<size_t> computeHyphenatedLineBreaks(const GfxRenderer& renderer, int fontId, int pageWidth,
                                                  std::vector<uint16_t>& wordWidths, std::vector<bool>& continuesVec,
                                                  std::vector<bool>& noSpaceBeforeVec);
  bool hyphenateWordAtIndex(size_t wordIndex, int availableWidth, const GfxRenderer& renderer, int fontId,
                            std::vector<uint16_t>& wordWidths, bool allowFallbackBreaks);
  void extractLine(size_t breakIndex, int pageWidth, const std::vector<uint16_t>& wordWidths,
                   const std::vector<bool>& continuesVec, const std::vector<bool>& noSpaceBeforeVec,
                   const std::vector<size_t>& lineBreakIndices,
                   const std::function<void(std::shared_ptr<TextBlock>)>& processLine, const GfxRenderer& renderer,
                   int fontId);
  std::vector<uint16_t> calculateWordWidths(const GfxRenderer& renderer, int fontId);

 public:
  explicit ParsedText(const bool extraParagraphSpacing, const bool hyphenationEnabled = false,
                      const bool focusReadingEnabled = false, const BlockStyle& blockStyle = BlockStyle())
      : blockStyle(blockStyle),
        extraParagraphSpacing(extraParagraphSpacing),
        hyphenationEnabled(hyphenationEnabled),
        focusReadingEnabled(focusReadingEnabled),
        isNaturalAlign(false),
        hasRtlWord(false) {}
  ~ParsedText() = default;

  void addWord(std::string word, EpdFontFamily::Style fontStyle, bool underline = false, bool attachToPrevious = false);
  void setRubyForWordAt(size_t index, const std::string& ruby);
  void setRubyGroupAt(size_t startIndex, size_t count, const std::string& ruby);
  EpdFontFamily::Style getWordStyleAt(size_t index) const {
    return index < wordStyles.size() ? wordStyles[index] : EpdFontFamily::REGULAR;
  }
  std::string getRubyTextAt(size_t index) const { return index < rubyTexts.size() ? rubyTexts[index] : std::string(); }
  void ensureRubyCapacity();
  void setBlockStyle(const BlockStyle& blockStyle) { this->blockStyle = blockStyle; }
  // [2026-11-26 v6·EPUB 版式接入] 每个文本块创建后调用一次(parser startNewTextBlock)。
  void setTypographySettings(const uint8_t letterSpacingPx, const uint8_t wordSpacingScalePct,
                             const uint8_t paraIndentChars) {
    letterSpacingPx_ = letterSpacingPx;
    wordSpacingScalePct_ = wordSpacingScalePct;
    paraIndentChars_ = paraIndentChars;
  }
  BlockStyle& getBlockStyle() { return blockStyle; }
  size_t size() const { return words.size(); }
  bool isEmpty() const { return words.empty(); }
  // [2026-10-27 OOM-budget] true = 本块的某次按比例大分配被堆预算拒绝(token 数组/宽度表),
  // 本块内容已不完整, 调用方必须放弃整块(而非继续渲染残缺文本)。
  bool hasOomFailure() const { return oomFailure_; }
  void layoutAndExtractLines(const GfxRenderer& renderer, int fontId, uint16_t viewportWidth,
                             const std::function<void(std::shared_ptr<TextBlock>)>& processLine,
                             bool includeLastLine = true);
};
