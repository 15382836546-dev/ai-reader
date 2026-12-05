#pragma once
#include <I18n.h>

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

#include "GfxRenderer.h"
#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"

class OptionPopup {
 public:
  void show(StrId titleId, const StrId* optionIds, int optionCount, int currentIndex,
            std::function<void(int)> onSelect) {
    title = I18N.get(titleId);
    ownedStrings.resize(optionCount);
    for (int i = 0; i < optionCount; i++) {
      ownedStrings[i] = I18N.get(optionIds[i]);
    }
    resetViewport(currentIndex, std::move(onSelect));
  }

  void show(const char* titleStr, const char* const* options, int optionCount, int currentIndex,
            std::function<void(int)> onSelect) {
    title = titleStr;
    ownedStrings.resize(optionCount);
    for (int i = 0; i < optionCount; i++) {
      ownedStrings[i] = options[i];
    }
    resetViewport(currentIndex, std::move(onSelect));
  }

  void show(StrId titleId, const std::vector<std::string>& options, int currentIndex,
            std::function<void(int)> onSelect) {
    title = I18N.get(titleId);
    ownedStrings = options;
    resetViewport(currentIndex, std::move(onSelect));
  }

  bool handleInput(MappedInputManager& input, const std::function<void()>& requestUpdate) {
    if (!active) return false;

    const int count = static_cast<int>(ownedStrings.size());
    int tx = 0;
    int ty = 0;
    if (input.wasScreenTouchDown(tx, ty)) {
      const auto& hitLayout = getLayout(input.getRenderer());
      // [2026-11-28 滚动] options 是【视口切片】的命中区(下标=视口行号), 真实选项下标
      //   = 视口首项 + 视口行号; 命中区只有一屏, 切片外的选项摸不到(先滑到视口再点)。
      for (int i = 0; i < static_cast<int>(hitLayout.options.size()); i++) {
        if (contains(hitLayout.options[i], tx, ty)) {
          const int realIndex = hitLayout.firstRealIndex + i;
          if (selectedIndex != realIndex) {
            selectedIndex = realIndex;
            requestUpdate();
          }
          break;
        }
      }
      return true;
    }
    if (input.wasScreenTapped(tx, ty)) {
      const auto& hitLayout = getLayout(input.getRenderer());
      for (int i = 0; i < static_cast<int>(hitLayout.options.size()); i++) {
        if (contains(hitLayout.options[i], tx, ty)) {
          selectedIndex = hitLayout.firstRealIndex + i;  // [2026-11-28 滚动] 视口行号→真实下标
          active = false;
          if (onSelectCallback) onSelectCallback(selectedIndex);
          requestUpdate();
          return true;
        }
      }
      // Taps on the dialog chrome (title, padding) keep the popup open; taps outside dismiss it
      if (contains(hitLayout.dialog, tx, ty)) return true;
      active = false;
      requestUpdate();
      return true;
    }

    // [2026-11-28 滚动] 上下滑动 = 翻视口(选中项不动, 与列表页 turnListPage 同语义)。
    //   放在 touch-down/tap 之后: wasScreenTouchDown 是电平触发(手指按住期间每轮都返回),
    //   滑动沿在松开后才成立, 此时 down/tap 均为 false, 能走到这里。
    const auto swipe = input.wasSwipe();
    if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
      const auto& lay = getLayout(input.getRenderer());
      if (lay.totalOptions > lay.visibleRows) {
        scrollOffset_ += (swipe == MappedInputManager::SwipeDir::Up) ? lay.visibleRows : -lay.visibleRows;
        scrollOffset_ = std::clamp(scrollOffset_, 0, std::max(0, lay.totalOptions - lay.visibleRows));
        layoutValid = false;  // 视口变了 → 切片/命中区/对话框几何全部重算
        requestUpdate();
      }
      return true;
    }

    if (input.wasPressed(MappedInputManager::Button::Up) || input.wasPressed(MappedInputManager::Button::Left)) {
      selectedIndex = (selectedIndex - 1 + count) % count;
      followSelection(input.getRenderer());  // [2026-11-28 滚动] 选中项移出视口 → 视口跟随
      requestUpdate();
      return true;
    } else if (input.wasPressed(MappedInputManager::Button::Down) ||
               input.wasPressed(MappedInputManager::Button::Right)) {
      selectedIndex = (selectedIndex + 1) % count;
      followSelection(input.getRenderer());
      requestUpdate();
      return true;
    } else if (input.wasPressed(MappedInputManager::Button::Confirm)) {
      active = false;
      if (onSelectCallback) onSelectCallback(selectedIndex);
      requestUpdate();
      return true;
    } else if (input.wasPressed(MappedInputManager::Button::Back)) {
      active = false;
      requestUpdate();
      return true;
    }
    return true;
  }

  bool processRender(GfxRenderer& renderer, const MappedInputManager& input) const {
    if (!active) return false;
    const auto popupLabels = input.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
    // [2026-11-25 fix] 叠加弹框前先清掉底部按钮提示带: 覆盖式弹框(删除确认/字体切换等)的底层
    //   画面已画过自己的提示标签(如文件浏览器的"首页/打开"), 而 Lyra 等主题的 drawButtonHints
    //   只画文字不清底(2026-08-22 去掉了 fill 白盒), 底层标签与弹框标签(返回/选择)字号宽度不同
    //   时会在同一槽位叠字(用户截图: 删除确认框弹出后底部"«返回"与"选择"重叠)。提示带高度取
    //   主题 metrics.buttonHintsHeight, 带内只有按钮提示(路径行在其上方), 整条清白不影响其它内容。
    const auto& hintMetrics = UITheme::getInstance().getMetrics();
    renderer.fillRect(0, renderer.getScreenHeight() - hintMetrics.buttonHintsHeight,
                      renderer.getScreenWidth(), hintMetrics.buttonHintsHeight, false);
    GUI.drawButtonHints(renderer, popupLabels.btn1, popupLabels.btn2, popupLabels.btn3, popupLabels.btn4);
    render(renderer);
    renderer.displayBuffer();
    return true;
  }

  void render(const GfxRenderer& renderer) const {
    if (!active) return;
    // [2026-10-23 fix] 按键路径(无触摸)不会经过 getLayout(), 必须在此兜底计算换行,
    //   否则 wrappedTitleLines_ 为空 → 退化为单行, 长标题(英文问句)溢出对话框。
    ensureTitleWrapped(renderer);
    // 标题可能已换行(存于 wrappedTitleLines_);未换行时退化为单行
    std::vector<std::string> titleLines = wrappedTitleLines_;
    if (titleLines.empty()) titleLines.push_back(title);
    // [2026-11-28 滚动] 视口切片: 只把当前视口内的选项交给 drawOptionPopup —— 主题绘制端
    //   按"传入的选项数"撑对话框(公式与 getLayout 逐字节同口径), 切片后对话框天然只占一屏。
    //   选中下标换算成【视口内行号】(切片内第几行), 选中框画在切片内的正确行上。
    //   选项总数一屏装得下时切片=全量, 行为与旧版逐字节一致。
    const Layout& lay = getLayout(renderer);
    const int first = lay.firstRealIndex;
    const int rows = static_cast<int>(lay.options.size());
    const std::vector<std::string> slice(ownedStrings.begin() + first, ownedStrings.begin() + first + rows);
    GUI.drawOptionPopup(renderer, titleLines, slice, selectedIndex - first, dimBackdrop_, sideMarginOverride_);

    // [2026-11-28 滚动] 内容超出一屏时在弹框右内缘画滚动条: 细轨道线 + 比例滑块
    //   (与列表页 drawList 的滚动条同风格, 只是搬进弹框内部, 不占选项区宽度)。
    if (lay.totalOptions > lay.visibleRows && rows > 0) {
      const int trackTop = lay.options.front().y;
      const int trackBottom = lay.options.back().y + lay.options.back().height;
      const int trackH = trackBottom - trackTop;
      if (trackH > 0) {
        const int thumbH = std::max(12, trackH * lay.visibleRows / lay.totalOptions);
        const int maxScroll = lay.totalOptions - lay.visibleRows;
        const int thumbY = trackTop + (trackH - thumbH) * scrollOffset_ / std::max(1, maxScroll);
        const int thumbX = lay.dialog.x + lay.dialog.width - 9;
        renderer.drawLine(thumbX + 2, trackTop, thumbX + 2, trackBottom, true);
        renderer.fillRect(thumbX, thumbY, 4, thumbH, true);
      }
    }
  }

  bool isActive() const { return active; }

  // 以下为"盖住当前画面"模态弹窗的可选项(默认关闭,不影响其它弹窗的旧行为):
  void setWrapTitle(bool v) { wrapTitle_ = v; }        // 标题过长时自动换行, 不超出对话框
  void setDimBackdrop(bool v) { dimBackdrop_ = v; }    // 绘制前先整屏点画遮罩, 盖住底层画面
  void setSideMargin(int v) { sideMarginOverride_ = v; } // 对话框与屏幕边缘的留白(覆盖主题默认 optionPopupDialogSideMargin)

 private:
  struct Layout {
    Rect dialog{0, 0, 0, 0};
    std::vector<Rect> options;  // [2026-11-28 滚动] 当前【视口切片】的命中区(下标=视口行号)
    int firstRealIndex = 0;     // 视口首行对应的真实选项下标(= scrollOffset_)
    int visibleRows = 0;        // 视口容量(屏幕高度能容纳的最大行数)
    int totalOptions = 0;       // 选项总数
  };

  // Text measurement is expensive and wasScreenTouchDown() is level-triggered, so the
  // layout is computed once per show() and cached rather than rebuilt every loop().
  const Layout& getLayout(const GfxRenderer& renderer) const {
    if (layoutValid) return layout;

    const auto& metrics = UITheme::getInstance().getMetrics();
    const auto pageWidth = renderer.getScreenWidth();
    const auto pageHeight = renderer.getScreenHeight();
    // [2026-11-11 用户指令] 选项字号 UI_12→NOTOSANS_14("改大一号"): CJK 选项本就经
    //   fallbackFontMap_ 走 14pt, 拉丁选项(如语言列表的 English)仍是 12pt 显得偏小;
    //   统一 14pt 后中英文字号一致。resolveTextFontId 会继续为 CJK 文本解析中文 fallback。
    const int optionFontId = NOTOSANS_14_FONT_ID;
    const EpdFontFamily::Style optionStyle =
        metrics.optionPopupOptionFontBold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;

    const int itemSpacing = metrics.optionPopupItemSpacing;
    const int innerPadding = metrics.optionPopupInnerPadding;
    const int selectionHPadding = metrics.optionPopupSelectionHPadding;
    const int selectionVPadding =
        metrics.optionPopupSelectionVPadding + kOptionPopupSelectionVPaddingExtra;  // [2026-11-11] 上下 +10
    // [2026-11-11 用户指令] 弹框左右边距 +20(kOptionPopupSideMarginExtra, 定义见 BaseTheme.h),
    //   与 BaseTheme::drawOptionPopup 绘制路径同值 —— 命中区(itemRect/dialog)与实际绘制永不漂移。
    const int sideMargin = (sideMarginOverride_ >= 0 ? sideMarginOverride_
                                                     : metrics.optionPopupDialogSideMargin) +
                           kOptionPopupSideMarginExtra;

    const int baseOptionLineHeight = renderer.getLineHeight(optionFontId);
    // [2026-11-11 v2 用户指令] 标题字号 UI_12→NOTOSANS_14(与 BaseTheme::drawOptionPopup 绘制
    //   同值), 行高取 CJK fallback 后的实际行高最大值 —— 命中区/弹框高度与绘制永不漂移。
    //   (ensureTitleWrapped 已在下方 :196 调过, wrappedTitleLines_ 对 wrapTitle_ 必非空。)
    int titleLineHeight = renderer.getLineHeight(NOTOSANS_14_FONT_ID);
    {
      const std::vector<std::string>& measureLines =
          (wrapTitle_ && !wrappedTitleLines_.empty()) ? wrappedTitleLines_
                                                      : std::vector<std::string>{title};
      for (const auto& l : measureLines) {
        const int rid = renderer.resolveTextFontId(NOTOSANS_14_FONT_ID, l.c_str(), EpdFontFamily::BOLD);
        titleLineHeight = std::max(titleLineHeight, renderer.getLineHeight(rid));
      }
    }

    // [2026-09-18 fix] CJK 选项经 fallbackFontMap_ 改走 14pt 字体, 其 advanceY 大于拉丁选项字号;
    //   与 BaseTheme::drawOptionPopup 保持一致: 取"实际绘制字号"的最大行高作为统一行高,
    //   否则命中热区(itemRect)与实际绘制行错位, 点选中文选项会偏到相邻行。
    //   [2026-11-28 滚动] 行高按【切片内选项】取最大 —— 绘制端 drawOptionPopup 也是按传入的
    //   切片选项算的, 两边同口径才不漂移。全局行高只用于"可视行数"预算(保守: 每片实际
    //   行高 ≤ 全局行高 → 实际框高 ≤ 预算框高, 绝不超出屏幕)。
    const int optionCount = static_cast<int>(ownedStrings.size());
    int globalLineH = baseOptionLineHeight;
    for (const auto& opt : ownedStrings) {
      const int rid = renderer.resolveTextFontId(optionFontId, opt.c_str(), optionStyle);
      globalLineH = std::max(globalLineH, renderer.getLineHeight(rid));
    }
    const int globalRowHeight = globalLineH + selectionVPadding * 2;
    const int rowStride = globalRowHeight + itemSpacing;

    // 标题块: 开启换行则按"对话框内容宽度"折行(与 render() 共用 ensureTitleWrapped); 否则单行。
    //   [2026-10-23 fix] titleBlockH 必须按实际行数累加: 原先写死一行高, 换行成 N 行后
    //   dialogH 偏矮 + firstItemY 偏上 → 触摸命中区与实际绘制行错位(与 BaseTheme.cpp:1207 对齐)。
    ensureTitleWrapped(renderer);
    int titleBlockH = titleLineHeight;
    if (wrapTitle_) {
      titleBlockH = std::max(1, static_cast<int>(wrappedTitleLines_.size())) * titleLineHeight;
    }

    // [2026-11-28 滚动] 可视行数预算: 旧实现 listHeight 按选项总数撑开、无屏幕钳制 ——
    //   选项一多(如 SD 字体装了 N 个后"设置→字体"的选择弹窗)对话框超出屏幕,
    //   屏外的选项画不出来且摸不到, 按键还能选中(看不见选的是哪个)。
    //   修法: 对话框高度钳到"屏幕高 - 上下 sideMargin", 反解出一屏最多几行; 装得下时
    //   visibleRows = optionCount, 几何公式与旧版逐字节一致(零行为变化)。
    const int maxDialogH = pageHeight - sideMargin * 2;
    const int fullListHeight = globalRowHeight * optionCount + itemSpacing * std::max(0, optionCount - 1);
    const int fullDialogH = titleBlockH + metrics.optionPopupTitleGap + kOptionPopupTitleGapExtra +
                            fullListHeight + innerPadding * 2;
    int visibleRows = optionCount;
    if (fullDialogH > maxDialogH) {
      const int availListH =
          maxDialogH - innerPadding * 2 - titleBlockH - metrics.optionPopupTitleGap - kOptionPopupTitleGapExtra;
      // rowHeight*N + spacing*(N-1) ≤ availListH  ⇔  N = (availListH + spacing) / (rowHeight + spacing)
      visibleRows = std::max(1, (availListH + itemSpacing) / rowStride);
    }

    // 视口钳制 + 打开时定位到选中项所在页(needFollowSelection_ 只在 show() 后首个布局生效,
    // 之后的滑动翻页/按键跟随都不再被这里打扰 —— 与列表页"原选中项不动"的语义一致)。
    const int maxScroll = std::max(0, optionCount - visibleRows);
    scrollOffset_ = std::clamp(scrollOffset_, 0, maxScroll);
    if (needFollowSelection_) {
      needFollowSelection_ = false;
      if (selectedIndex < scrollOffset_) {
        scrollOffset_ = selectedIndex;
      } else if (selectedIndex >= scrollOffset_ + visibleRows) {
        scrollOffset_ = std::max(0, selectedIndex - visibleRows + 1);
      }
    }

    // 视口切片: [scrollOffset_, scrollOffset_+rowsShown)
    const int rowsShown = std::min(visibleRows, optionCount - scrollOffset_);

    // 切片测量 —— 必须与 BaseTheme::drawOptionPopup(切片)逐字节同口径:
    //   rowHeight/dialogW/dialogH/dialogX/dialogY/firstItemY 全部按切片重算, 命中区与绘制永不漂移。
    int sliceLineH = baseOptionLineHeight;
    for (int i = scrollOffset_; i < scrollOffset_ + rowsShown; i++) {
      const int rid = renderer.resolveTextFontId(optionFontId, ownedStrings[i].c_str(), optionStyle);
      sliceLineH = std::max(sliceLineH, renderer.getLineHeight(rid));
    }
    const int rowHeight = sliceLineH + selectionVPadding * 2;

    // 对话框宽度由"最长标题行 or 最长切片选项"决定(与绘制端同: 测量同步 NOTOSANS_14)
    int maxTextWidth = 0;
    {
      const std::vector<std::string>& measureLines =
          (wrapTitle_ && !wrappedTitleLines_.empty()) ? wrappedTitleLines_
                                                      : std::vector<std::string>{title};
      for (const auto& l : measureLines) {
        const int w = renderer.getTextWidth(NOTOSANS_14_FONT_ID, l.c_str(), EpdFontFamily::BOLD);
        if (w > maxTextWidth) maxTextWidth = w;
      }
    }
    for (int i = scrollOffset_; i < scrollOffset_ + rowsShown; i++) {
      const int w = renderer.getTextWidth(optionFontId, ownedStrings[i].c_str(), optionStyle);
      if (w > maxTextWidth) maxTextWidth = w;
    }

    // 与 BaseTheme::drawOptionPopup 逐字节同式(itemSpacing*(rowsShown-1), 不加 max 钳制 ——
    // rowsShown≥1 时两者恒等, rowsShown==0 的空弹窗边缘场景也与绘制端一致不漂移)。
    const int listHeight = rowHeight * rowsShown + itemSpacing * (rowsShown - 1);
    const int dialogW = std::min((maxTextWidth + innerPadding * 2 + selectionHPadding * 2) * 12 / 10,
                                 pageWidth - sideMargin * 2);
    const int contentHeight = titleBlockH + metrics.optionPopupTitleGap + kOptionPopupTitleGapExtra + listHeight;
    const int dialogH = contentHeight + innerPadding * 2;
    const int dialogX = (pageWidth - dialogW) / 2;
    const int dialogY = (pageHeight - dialogH) / 2;
    const int itemRectX = dialogX + innerPadding;
    const int itemRectW = dialogW - innerPadding * 2;
    const int firstItemY = dialogY + innerPadding + titleBlockH + metrics.optionPopupTitleGap + kOptionPopupTitleGapExtra;

    layout.dialog = Rect{dialogX, dialogY, dialogW, dialogH};
    layout.options.clear();
    layout.options.reserve(rowsShown);
    for (int i = 0; i < rowsShown; i++) {
      layout.options.push_back(Rect{itemRectX, firstItemY + i * (rowHeight + itemSpacing), itemRectW, rowHeight});
    }
    layout.firstRealIndex = scrollOffset_;
    layout.visibleRows = visibleRows;
    layout.totalOptions = optionCount;
    layoutValid = true;
    return layout;
  }

  static bool contains(const Rect& rect, const int x, const int y) {
    return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
  }

  // 【作用】若开启标题换行(wrapTitle_)且尚未计算, 按"对话框内容宽度"把 title 折成多行存入
  //   wrappedTitleLines_(供 render 绘制与 getLayout 布局/命中区共用)。
  // 【入参】renderer: 只用于取主题 metrics / 屏宽 / getTextWidth 测量, 不做任何绘制。
  // 【返回值】无; 结果落在成员 wrappedTitleLines_(const 方法内写 mutable 成员)。
  //   [2026-10-23 fix] 原先换行只在 getLayout()(仅触摸路径执行)里算, 按键打开的弹框
  //   render() 拿到空缓存退化为单行 → 长标题溢出对话框(用户截图 bug 根因)。
  void ensureTitleWrapped(const GfxRenderer& renderer) const {
    if (!wrapTitle_ || !wrappedTitleLines_.empty()) return;
    const auto& metrics = UITheme::getInstance().getMetrics();
    const int innerPadding = metrics.optionPopupInnerPadding;
    // [2026-11-11 用户指令] 折行宽度与弹框边距同步 +20(kOptionPopupSideMarginExtra), 保证
    //   "折行宽度" ≤ "弹框内容宽度", 长标题折行后不会溢出对话框。
    const int sideMargin = (sideMarginOverride_ >= 0 ? sideMarginOverride_
                                                     : metrics.optionPopupDialogSideMargin) +
                           kOptionPopupSideMarginExtra;
    wrappedTitleLines_ = wrapTitleText(renderer, title, NOTOSANS_14_FONT_ID, EpdFontFamily::BOLD,
                                       renderer.getScreenWidth() - sideMargin * 2 - innerPadding * 2);
  }

  bool active = false;
  std::string title;
  std::vector<std::string> ownedStrings;
  int selectedIndex = 0;
  std::function<void(int)> onSelectCallback;
  mutable Layout layout;
  mutable bool layoutValid = false;

  // [2026-11-28 滚动] 视口状态: 选项一屏装不下时只显示 [scrollOffset_, scrollOffset_+可视行数)。
  //   scrollOffset_/needFollowSelection_ 在 const getLayout() 内也会被钳制/消费(与
  //   wrappedTitleLines_ 同款 mutable 模式), 故声明为 mutable。
  mutable int scrollOffset_ = 0;          // 视口首项的真实选项下标
  mutable bool needFollowSelection_ = false;  // show() 后首个布局把视口定位到选中项所在页

  // 【作用】show() 三重载共用的弹窗初始化尾段: 选中项/回调 + 视口复位(视口从头开始,
  //   首个布局由 getLayout 内 needFollowSelection_ 定位到选中项所在页)。
  void resetViewport(int currentIndex, std::function<void(int)> onSelect) {
    selectedIndex = currentIndex;
    onSelectCallback = std::move(onSelect);
    scrollOffset_ = 0;
    needFollowSelection_ = true;
    layoutValid = false;
    wrappedTitleLines_.clear();  // 重置换行缓存: 新 title 需重新折行(旧行属于上一次弹框)
    active = true;
  }

  // 【作用】[2026-11-28 滚动] 按键移动选中项后调用: 选中项移出视口(滚动列表上下边缘)时
  //   把视口平移到包含它(与列表页按键导航跟随语义一致)。已在视口内则不动。
  void followSelection(const GfxRenderer& renderer) {
    const auto& lay = getLayout(renderer);  // 顺带做 scrollOffset_ 范围钳制 + 拿可视行数
    if (selectedIndex < scrollOffset_) {
      scrollOffset_ = selectedIndex;
      layoutValid = false;
    } else if (selectedIndex >= scrollOffset_ + lay.visibleRows) {
      scrollOffset_ = std::max(0, selectedIndex - lay.visibleRows + 1);
      layoutValid = false;
    }
  }

  // "盖住当前画面"模态弹窗的可选项
  // [2026-11-11 用户指令] wrapTitle_ 默认 true: 标题一行放不下时自动换行(组件已有折行机制,
  //   getLayout 的 titleBlockH 按实际行数累加), 不再依赖各调用方记得 setWrapTitle(true)。
  bool wrapTitle_ = true;             // 标题自动换行
  bool dimBackdrop_ = false;          // 整屏遮罩
  int sideMarginOverride_ = -1;       // 对话框边距(<0 用主题默认)
  mutable std::vector<std::string> wrappedTitleLines_;  // 换行后的标题行(供 render 与布局共用)

  // 贪心单词换行: 在 maxWidth 内把 text 折成多行(空格/换行分词, 超长单词硬拆)。
  static std::vector<std::string> wrapTitleText(const GfxRenderer& renderer, const std::string& text,
                                                 int fontId, EpdFontFamily::Style style, int maxWidth) {
    std::vector<std::string> lines;
    std::string line;
    auto lineWidth = [&](const std::string& s) { return renderer.getTextWidth(fontId, s.c_str(), style); };
    // 先按空格/显式换行切词
    std::vector<std::string> tokens;
    std::string w;
    for (char c : text) {
      if (c == ' ' || c == '\n') {
        if (!w.empty()) {
          tokens.push_back(w);
          w.clear();
        }
        if (c == '\n') tokens.push_back("\n");
      } else {
        w += c;
      }
    }
    if (!w.empty()) tokens.push_back(w);

    for (const auto& t : tokens) {
      if (t == "\n") {
        if (!line.empty()) {
          lines.push_back(line);
          line.clear();
        }
        continue;
      }
      const std::string candidate = line.empty() ? t : line + " " + t;
      if (lineWidth(candidate) <= maxWidth) {
        line = candidate;
      } else {
        if (!line.empty()) {
          lines.push_back(line);
          line = t;
        } else if (lineWidth(t) > maxWidth) {
          // 单个词超过一行: 逐字符硬拆
          std::string cur;
          for (char ch : t) {
            if (!cur.empty() && lineWidth(cur + ch) > maxWidth) {
              lines.push_back(cur);
              cur = ch;
            } else {
              cur += ch;
            }
          }
          line = cur;
        } else {
          line = t;
        }
      }
    }
    if (!line.empty()) lines.push_back(line);
    if (lines.empty()) lines.push_back("");
    return lines;
  }
};
