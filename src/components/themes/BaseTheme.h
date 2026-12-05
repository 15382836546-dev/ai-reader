#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class GfxRenderer;
struct RecentBook;

struct Rect {
  int x;
  int y;
  int width;
  int height;

  explicit Rect(int x = 0, int y = 0, int width = 0, int height = 0) : x(x), y(y), width(width), height(height) {}
};

// [2026-11-11 用户指令] OptionPopup 弹框左右与屏幕的最小留白在主题默认(optionPopupDialogSideMargin=20)
//   基础上再各加 20px —— 截图实测弹框几乎顶满屏宽, 观感太挤。所有 drawOptionPopup 重载
//   (BaseTheme.cpp 两处)与 OptionPopup::getLayout/ensureTitleWrapped(触摸命中区/折行宽度)共用,
//   保证"绘制"与"命中区"永不漂移。constexpr 全局常量(内部链接, 多 include 安全)。
inline constexpr int kOptionPopupSideMarginExtra = 20;

// [2026-11-11 用户指令·v2] 选项行的上下内边距不再加 extra(回退到主题默认
//   optionPopupSelectionVPadding=12) —— 早前 +10 让选中黑块过高("选项的空间大, 内容空间小",
//   用户 18:00 反馈要求反过来: 信息区大、选项区矮)。常量保留(=0)避免改动两处调用点。
inline constexpr int kOptionPopupSelectionVPaddingExtra = 0;

// [2026-11-11 用户指令] OptionPopup 标题区(分隔线)与选项区之间的间距在主题默认
//   (optionPopupTitleGap)基础上再 +10 —— 截图实测"立刻重启"选项紧贴标题分隔线, 太挤。
//   分隔线自身位置(sepY = y + gap/2)不动, 只把选项区起点下移。绘制(BaseTheme.cpp 两处
//   drawOptionPopup 重载)与命中区(OptionPopup::getLayout)/弹框高度共用此常量。
inline constexpr int kOptionPopupTitleGapExtra = 10;

struct TabInfo {
  const char* label;
  bool selected;
};

struct ThemeMetrics {
  int batteryWidth;
  int batteryHeight;

  int topPadding;
  int batteryBarHeight;
  int headerHeight;
  int verticalSpacing;

  int previewPadding;
  int previewHeightPercent;

  int contentSidePadding;
  int listRowHeight;
  int listWithSubtitleRowHeight;
  int menuRowHeight;
  int menuSpacing;

  int tabSpacing;
  int tabBarHeight;

  int scrollBarWidth;
  int scrollBarRightOffset;

  int homeTopPadding;
  int homeCoverHeight;
  int homeCoverTileHeight;
  int homeRecentBooksCount;
  bool homeContinueReadingInMenu;
  int homeMenuTopOffset;
  int homeMenuGridColumns;   // 首页菜单网格列数(2 = 两列)
  int homeMenuGridPadding;  // 网格整体外边距(四周留白)
  int homeMenuGridGap;      // 单元格之间的间距

  int buttonHintsHeight;
  int sideButtonHintsWidth;

  int progressBarHeight;
  int progressBarMarginTop;
  int statusBarHorizontalMargin;
  int statusBarVerticalMargin;
  int keyboardKeyHeight;
  int keyboardKeySpacing;
  bool keyboardCenteredText;
  int keyboardVerticalOffset;
  int keyboardTextFieldWidthPercent;
  int keyboardWidthPercent;

  float popupTopOffsetRatio;
  int popupMarginX;
  int popupMarginY;
  int popupFrameThickness;
  int popupCornerRadius;
  bool popupTextBold;
  bool popupTextInverted;
  int popupTextBaselineOffsetY;
  int popupProgressBarHeight;
  bool popupProgressDrawOutline;
  bool popupProgressClampPercent;
  bool popupProgressFillInverted;
  bool popupProgressOutlineInverted;

  int optionPopupItemSpacing;
  int optionPopupInnerPadding;
  int optionPopupSelectionHPadding;
  int optionPopupSelectionVPadding;
  int optionPopupTitleGap;
  bool optionPopupOptionFontBold;
  int optionPopupSelectionRadius;
  bool optionPopupSelectionLight;
  bool optionPopupDrawAllRows;
  int optionPopupDialogSideMargin;
  bool optionPopupTitleSeparator;

  int textFieldHorizontalPadding;
  int textFieldNormalThickness;
  int textFieldCursorThickness;
  int textFieldLineEndOffset;
};

enum UIIcon { None = 0, Folder, Text, Image, Book, File, Recent, Settings, Transfer, Library, Wifi, Hotspot, Bookmark, QrCode, CloudDownload, UpdateApp };

// Default theme implementation (Classic Theme)
// Additional themes can inherit from this and override methods as needed

namespace BaseMetrics {
constexpr ThemeMetrics values = {.batteryWidth = 15,
                                 .batteryHeight = 12,
                                 .topPadding = 5,
                                 .batteryBarHeight = 20,
                                 .headerHeight = 45,
                                 .verticalSpacing = 10,
                                 .previewPadding = 12,
                                 .previewHeightPercent = 30,
                                 .contentSidePadding = 20,
                                 .listRowHeight = 30,
                                 .listWithSubtitleRowHeight = 50,
                                 .menuRowHeight = 45,
                                 .menuSpacing = 8,
                                 .tabSpacing = 10,
                                 .tabBarHeight = 50,
                                 .scrollBarWidth = 4,
                                 .scrollBarRightOffset = 5,
                                 .homeTopPadding = 40,
                                 .homeCoverHeight = 400,
                                 .homeCoverTileHeight = 400,
                                 .homeRecentBooksCount = 1,
                                 .homeContinueReadingInMenu = false,
                                 .homeMenuTopOffset = 10,
                                 .homeMenuGridColumns = 3,
                                 .homeMenuGridPadding = 16,
                                 .homeMenuGridGap = 16,
                                 .buttonHintsHeight = 40,
                                 .sideButtonHintsWidth = 30,
                                 .progressBarHeight = 16,
                                 .progressBarMarginTop = 1,
                                 .statusBarHorizontalMargin = 5,
                                 .statusBarVerticalMargin = 19,
                                 .keyboardKeyHeight = 48,
                                 .keyboardKeySpacing = 0,
                                 .keyboardCenteredText = false,
                                 .keyboardVerticalOffset = -13,
                                 .keyboardTextFieldWidthPercent = 85,
                                 .keyboardWidthPercent = 94,
                                 .popupTopOffsetRatio = 0.075f,
                                 .popupMarginX = 15,
                                 .popupMarginY = 15,
                                 .popupFrameThickness = 2,
                                 .popupCornerRadius = 0,
                                 .popupTextBold = true,
                                 .popupTextInverted = true,
                                 .popupTextBaselineOffsetY = -2,
                                 .popupProgressBarHeight = 4,
                                 .popupProgressDrawOutline = false,
                                 .popupProgressClampPercent = false,
                                 .popupProgressFillInverted = true,
                                 .popupProgressOutlineInverted = true,
                                 .optionPopupItemSpacing = 6,
                                 .optionPopupInnerPadding = 16,
                                 .optionPopupSelectionHPadding = 8,
                                 .optionPopupSelectionVPadding = 4,
                                 .optionPopupTitleGap = 10,
                                 .optionPopupOptionFontBold = true,
                                 .optionPopupSelectionRadius = 0,
                                 .optionPopupSelectionLight = false,
                                 .optionPopupDrawAllRows = false,
                                 .optionPopupDialogSideMargin = 20,
                                 .optionPopupTitleSeparator = true,
                                 .textFieldHorizontalPadding = 6,
                                 .textFieldNormalThickness = 1,
                                 .textFieldCursorThickness = 3,
                                 .textFieldLineEndOffset = 0};
}

class BaseTheme {
 public:
  virtual ~BaseTheme() = default;

  // Component drawing methods
  void drawProgressBar(const GfxRenderer& renderer, Rect rect, size_t current, size_t total,
                       bool showPercent = true) const;
  void drawBatteryLeft(const GfxRenderer& renderer, Rect rect,
                       bool showPercentage = true) const;  // Left aligned (reader mode)
  void drawBatteryRight(const GfxRenderer& renderer, Rect rect,
                        bool showPercentage = true) const;  // Right aligned (UI headers)
  virtual void fillBatteryIcon(const GfxRenderer& renderer, Rect rect, uint16_t percentage) const;
  virtual void drawButtonHints(GfxRenderer& renderer, const char* btn1, const char* btn2, const char* btn3,
                               const char* btn4) const;
  virtual void drawSideButtonHints(const GfxRenderer& renderer, const char* topBtn, const char* bottomBtn) const;
  // 【作用】[2026-11-13 e39p1_touch] 返回底部按键提示条第 slot 格的【点击热区】(逻辑坐标系)。
  //   slot 按硬件位序: 0=BACK, 1=CONFIRM, 2=LEFT, 3=RIGHT —— 与 mapLabels 返回的 btn1..btn4
  //   左→右顺序一致。触摸点击落在热区内时, MappedInputManager 把它合成为对应逻辑按键
  //   ("提示词可点 = 触发该按键"), 因此热区必须与本主题 drawButtonHints 的实际绘制位置
  //   严格一致 —— 各主题 override 返回自己的布局, 严禁凭记忆猜测别的主题的矩形。
  // 【入参】slot 0..3; screenW/screenH 为逻辑坐标系屏幕尺寸(renderer.getScreenWidth/Height)。
  // 【返回值】Rect; width<=0 表示该 slot 无热区(调用方跳过)。
#ifdef ENABLE_E39P1_TOUCH
  virtual Rect getButtonHintRect(int slot, int screenW, int screenH) const;
#endif
  virtual int getListRowStep(bool hasSubtitle) const;
  virtual int getListPageItems(int contentHeight, bool hasSubtitle) const;
  virtual void drawList(const GfxRenderer& renderer, Rect rect, int itemCount, int selectedIndex,
                        const std::function<std::string(int index)>& rowTitle,
                        const std::function<std::string(int index)>& rowSubtitle = nullptr,
                        const std::function<UIIcon(int index)>& rowIcon = nullptr,
                        const std::function<std::string(int index)>& rowValue = nullptr, bool highlightValue = false,
                        const std::function<bool(int index)>& rowDimmed = nullptr,
                        int rowHeight = -1, int iconSizeOverride = -1,
                        int selectionHPaddingOverride = -1, int titleFontIdOverride = -1,
                        // [2026-11-14 e39p1_touch] >=0 = 由 Activity 列表视口指定显示页首项,
                        // selectedIndex 可以不落在该页(此时不高亮任何行); -1 = 旧行为(按选中项推导页)。
                        int pageStartOverride = -1,
                        // [2026-11-23 我的字体] 值列字体 ID 覆盖(-1 = 跟随标题字号, 旧行为)。
                        //   两行列表(名字+路径)的值列"已选择/文件缺失"需要比标题小一号 → 传 UI_12。
                        int valueFontIdOverride = -1,
                        // [2026-11-24 我的字体] true = 副标题(路径等次级信息)绘制后做棋盘格抖动
                        //   变浅灰 —— 12 号已是设备最小字号, 用灰度拉开与主标题的层级。
                        bool graySubtitle = false,
                        // [2026-11-24 我的字体] 两行排版(标题+副标题)的标题-副标题间距覆盖(px):
                        //   >=0 时两行文字块改为"垂直居中 + 指定间距"排版(替代旧的标题贴顶+副标题贴底),
                        //   行首尾因此自然留出边距 —— 用户需求: 标题与路径间距改 20, 省下的空间补给
                        //   相框边上的留白。-1 = 旧行为(标题贴顶 4px / 副标题贴底 6px)。
                        int subtitleGapOverride = -1) const;
  virtual void drawHeader(const GfxRenderer& renderer, Rect rect, const char* title,
                          const char* subtitle = nullptr, bool titleVerticallyCentered = false) const;
  virtual void drawSubHeader(const GfxRenderer& renderer, Rect rect, const char* label,
                             const char* rightLabel = nullptr) const;
  virtual void drawTabBar(const GfxRenderer& renderer, Rect rect, const std::vector<TabInfo>& tabs,
                          bool selected) const;
  virtual bool tabIndexFromPoint(const GfxRenderer& renderer, Rect rect, const std::vector<TabInfo>& tabs, int x, int y,
                                 int& index) const;
  virtual void drawRecentBookCover(GfxRenderer& renderer, Rect rect, const std::vector<RecentBook>& recentBooks,
                                   const int selectorIndex, bool& coverRendered, bool& coverBufferStored,
                                   bool& bufferRestored, std::function<bool()> storeCoverBuffer) const;
  virtual void drawButtonMenu(GfxRenderer& renderer, Rect rect, int buttonCount, int selectedIndex,
                              const std::function<std::string(int index)>& buttonLabel,
                              const std::function<UIIcon(int index)>& rowIcon) const;
  // 首页菜单网格几何辅助: 让渲染(drawButtonMenu)与输入命中(loop)共用同一套单元格布局
  virtual Rect homeMenuCellRect(Rect gridRect, int index, int count) const;
  virtual int homeMenuCellAtPoint(Rect gridRect, int count, int px, int py) const;
  virtual Rect drawPopup(const GfxRenderer& renderer, const char* message, bool refresh = true,
                         const char* subtitle = nullptr) const;
  //  [2026-10-24] TXT 阅读器"新建索引"专属弹窗。
  //  仅 TXT 阅读器三处索引调用使用; 通用 drawPopup(黑底白字小 toast) 保持不变。
  //  [2026-10-27] bookTitle —— 可选书名(非空时在【屏幕】顶部居中显示, 顶部 margin 30px,
  //  超宽按 UTF-8 字符边界截断加 "..."; nullptr/空串 = 不显示, 旧调用方零改动)。
  //  [2026-10-27 v2 整页改版·用户选定 C2-1 样式] 弃白卡片, 改整页排版:
  //    顶部书名 + 通栏细线 → 中央主标题(drawTextScaledNN 3× 最近邻放大, 字库仅 14/12px 一档,
  //    无大字号字库故用整数倍放大, 与 LyraTheme 图标 3× 同款技术) → 「全书约 N 页」估算行
  //    (estimatedTotalPages>0 时显示, 建索引前只有估算值, 前后缀 i18n 拼接) → 底部提示语
  //    (调用方已拼接预计耗时) → 底部虚线装饰。全部元素为矢量/字形绘制, BW 安全。
  //  estimatedTotalPages — 估算总页数(estimateTotalPages()); <=0 时隐藏估算行。
  //  builtPages — [2026-10-27 lazy-first] 已建页数进度(实时, 非估算); >0 时优先显示"已索引 X 页",
  //    覆盖 estimatedTotalPages 估算行; <=0(如 EPUB 整本同步构建、驻留态 pageOffsets 在 SD)时回退估算行。默认 -1 = 未知。
  //  targetPages — [2026-11-27 恢复整页索引界面] 跳页目标总页数(jumpTargetPage_+1); >0 且 builtPages>0
  //    时进度行改显示 "builtPages/targetPages"(纯数字, 语言无关, 保留原 toast 的 N/M 口径);
  //    <=0(懒重建/EPUB 等无目标)保持"已索引 X 页"旧行为。默认 -1, 旧调用方零改动。
  virtual Rect drawIndexingPopup(const GfxRenderer& renderer, const char* title, const char* subtitle,
                                 bool refresh = true, const char* bookTitle = nullptr,
                                 int estimatedTotalPages = 0, int builtPages = -1,
                                 int targetPages = -1) const;
  //  [2026-11-27 v2 书页快照版式] drawIndexingScreen —— TXT 阅读器"正在索引"整页界面(第二版)。
  //  【作用】取代 v1 drawIndexingPopup 在 TXT 的调用位(EPUB 与 indexStyle 临时大白卡仍用 v1):
  //          顶部书名+通栏细线 → 进度行(N/M 或 pN) → 【正文书页预览】(正在建那页开头几行,
  //          用阅读器当前字体/字号/行距/边距渲染, 用户指令"索引到第几页就显示那页的几行内容")
  //          → 底部进度条+百分比 → 耗时提示。全部文本统一用 bodyFontId(阅读器当前字体)绘制,
  //          不再 3× 最近邻放大 UI 字库(14px 位图放大锯齿 = v1 观感差的根源)。
  //  【入参】title —— 进度行前缀(i18n "正在索引"); bookTitle —— 顶部书名(可空);
  //          bodyFontId —— 阅读器当前正文字体 ID(所有文本用它); lineAdvancePx —— 正文行步进;
  //          marginLeft —— 预览行左起(与正文页边距一致); previewLines —— 预览行(loop 任务
  //          经 captureIndexPreview 采集, 空指针/空表 = 不画预览); builtPages —— 已建页数+1
  //          (调用方换算 1-based 口径); targetPages —— 目标总页(<=0 时进度行显示 "pN"、不画进度条);
  //          progressPct —— 0..100 进度条填充(<0 不画); timeHint —— 底部耗时提示(可空);
  //          refresh —— 画完是否推屏(默认 true; 调用方要叠画提示条时传 false 自行推屏)。
  //  【返回值】Rect —— 全屏矩形(调用方当前未使用)。
  virtual Rect drawIndexingScreen(const GfxRenderer& renderer, const char* title, const char* bookTitle,
                                  int bodyFontId, int lineAdvancePx, int marginLeft,
                                  const std::vector<std::string>* previewLines,
                                  int builtPages, int targetPages, int progressPct,
                                  const char* timeHint, bool refresh = true) const;
  //  [2026-10-27] 索引弹窗副标题工厂: 供 TXT / EPUB 等阅读器统一复用, 避免各阅读器重复分档逻辑。
  //  [2026-10-27 用户指令·去掉"后台索引"提示] 现恒返回空串(旧"后台建立索引, 已建好的部分可直接
  //  阅读"文案与分帧协作构建的现行为不符, 已随 yaml 键一并删除), 空 subtitle 时
  //  drawIndexingPopup 自动跳过底部提示行。注释不写字面 STR_* 键名, 防 gen_i18n.py 裸 token 误判。
  std::string indexingSubtitle(size_t fileSize) const;
  //  [2026-10-27] 仅返回按文件大小分档的耗时句(const char* 指向 I18n 常量, 生命周期安全), 供 indexingSubtitle 复用。
  static const char* indexingTimeHint(size_t fileSize);
  //  [2026-10-26] 低电量弹窗: 白底黑字 + 单层细黑框 + 电池/闪电图标。经 setOverlayDrawHook 叠加在所有界面之上。
  //  title 为本地化标题(如 tr(STR_BATTERY_LOW)); hint 为底部提示行(如 tr(STR_BATTERY_LOW_HINT), 可 nullptr);
  //  通用 drawPopup(黑底白字小 toast) 保持不变。
  virtual Rect drawLowBatteryPopup(const GfxRenderer& renderer, const char* title, const char* hint,
                                   bool refresh = true) const;
  virtual void drawOptionPopup(const GfxRenderer& renderer, const char* title, const std::vector<std::string>& options,
                               int selectedIndex) const;
  // 重载: 支持多行标题(换行) + 整屏遮罩(dimBackdrop) + 自定义边距(sideMargin<0 用主题默认)。
  // 用于"盖住当前画面"的模态弹窗,默认参数保持旧行为不变,不影响其它调用点。
  virtual void drawOptionPopup(const GfxRenderer& renderer, const std::vector<std::string>& titleLines,
                               const std::vector<std::string>& options, int selectedIndex, bool dimBackdrop = false,
                               int sideMargin = -1) const;
  virtual void fillPopupProgress(const GfxRenderer& renderer, const Rect& layout, const int progress) const;
  // chapterProgress: 当前章节的阅读进度(0.0~1.0)。仅在 STATUS_BAR_PROGRESS_BAR::CHAPTER_PROGRESS
  // 模式下使用——EPUB 传入章节页进度(按章计算), 非 EPUB 或预览传入 -1.0f 表示"无章节概念",
  // 此时回退到全书进度(符合"非 EPUB 默认按全书"的需求)。默认值 -1.0f 让现有调用点无需改动。
  void drawStatusBar(GfxRenderer& renderer, const float bookProgress, const int currentPage, const int pageCount,
                     std::string title, const int paddingBottom = 0, const int textYOffset = 0,
                     const bool fillMargin = true, const bool isPageBookmarked = false,
                     const bool pageCountEstimated = false, const float chapterProgress = -1.0f) const;
  // [2026-11-23 用户指令] 阅读页专属状态栏, 三段式布局: 左=电池图标+电量百分比, 中=章节名
  //   (超长省略号截断, 绝不越过右侧页码), 右=页码 X/Y(估算态 ~N+)。与通用 drawStatusBar 分离,
  //   UI 其它屏幕不受影响。进度条(若启用)沿用原几何铺满屏宽。
  void drawReaderStatusBar(GfxRenderer& renderer, const float bookProgress, const int currentPage,
                           const int pageCount, std::string chapterTitle, const int textYOffset,
                           const bool isPageBookmarked, const bool pageCountEstimated,
                           const float chapterProgress = -1.0f) const;
  void drawHelpText(const GfxRenderer& renderer, Rect rect, const char* label) const;
  virtual void drawTextField(const GfxRenderer& renderer, Rect rect, const int textWidth, bool cursorMode = false,
                             int contentStartX = 0, int contentWidth = 0) const;
  virtual bool showsFileIcons() const { return false; }

  // Shared constants and helpers for battery drawing (used by all themes)
  static constexpr int batteryPercentSpacing = 4;
  static void drawBatteryOutline(const GfxRenderer& renderer, int x, int y, int battWidth, int rectHeight);
  static void drawBatteryLightningBolt(const GfxRenderer& renderer, int boltX, int boltY);

 private:
  // =====================================================================
  //  [2026-10-23 toast 重叠修复] 连续 drawPopup 时清掉上一个 toast 的帧缓冲残留
  //  【背景】popup 宽度随文本变化（w = textWidth + marginX*2），新 popup 的白外框只盖得住
  //          自己——旧 popup 比新 popup 宽时（如 "INDEX FAILED" 弹完再弹 "INDEXING"），
  //          两侧旧黑框/旧文字残留在帧缓冲里，DU 推屏后新旧 toast 文字重叠。
  //  【方案】每次 drawPopup 快照两份像素（域 = 内容 rect 外扩 frameThickness，逻辑坐标）：
  //            bg  —— 画 popup 前的页面背景
  //            pix —— 画 popup 后该域的最终像素（白外框+黑框+文字）
  //          下次 drawPopup 先读帧缓冲同域与 pix 逐字节比对：一致 = 旧 popup 仍驻留
  //          （期间无整页重绘）→ 用 bg 精确还原背景再画新 popup；不一致 = 页面已重绘
  //          （旧 popup 已被整页重画覆盖）→ 跳过恢复。像素级判定，零误恢复/零漏恢复。
  //  【存储】堆成员：BaseTheme 对象由 UITheme 的 unique_ptr 持有（堆分配），新增字段
  //          不增加 .bss 静态占用，符合 DRAM 铁律（dramTotal 不变）。
  //  【失效】主题切换（setTheme 换对象）后跟踪自然清零，且切主题必全屏重绘，无残留窗口。
  // =====================================================================
  struct PopupTrace {
    int x = 0, y = 0, w = 0, h = 0;  // 快照域（逻辑坐标，内容 rect 外扩 frameThickness 后）
    size_t bytes = 0;                // 快照域实际读写字节数（readFramebufferRegion 对齐后）
    size_t cap = 0;                  // buf 堆容量（= 3*bytes：[bg][pix][cmp] 三段各 bytes）
    std::unique_ptr<uint8_t[]> buf;  // 懒分配复用，避免每次 drawPopup 堆临时分配产生碎片
    bool valid = false;              // 上一次 drawPopup 是否成功建立跟踪
  };
  mutable PopupTrace popupTrace_;

  // 【作用】判定上一次 popup 是否仍驻留在帧缓冲（未被页面重绘覆盖）。
  //  【入参】renderer —— 只读渲染器。
  //  【返回值】true = 帧缓冲该域像素与 pix 快照逐字节一致（可安全还原 bg）；
  //           false = 不一致/域越界/无有效跟踪（跳过恢复）。
  bool popupTraceMatches(const GfxRenderer& renderer) const;
};
