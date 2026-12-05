#pragma once
#include <CrossPointSettings.h>
#include <HalStorage.h>
#include <I18n.h>
#include <SdCardFontRegistry.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "activities/ActivityResult.h"
#include "components/OptionPopup.h"
#include "util/ButtonNavigator.h"

// TextSettingsPanelActivity —— 阅读菜单"文字设置"面板(2026-11-25 用户指令; 历经 v2 视觉对齐
//   设置页 / v3 导航返工 / v4 按键语义返工, 均真机反馈驱动)。
//
// 【一期范围】大小(当前字体家族实际支持的字号列表, readerFontPointSizes()) + 版式 4 项
//   (行距/段间距/对齐/页边距)。
// 【二期 v5·2026-11-25 用户指令】①行距改 7 档百分比弹窗(0%/+10%/+20%(默认)/+30%/+45%/+60%/+75%,
//   与设置页 OptionPopup 同组件); ②版式补齐 3 行(字间距/段落缩进/…, 循环档) → 版式页曾为 7 行。
//   —— [2026-11-26 v6 已接 EPUB] 三项经 spec.wordSpacingScalePct/letterSpacingPx/paraIndentChars
//   进 EPUB 排版引擎与 SCT 缓存校验。
//   —— [2026-11-26 用户指令"布局的词间距不要了"] 词间距行已删除, 该参数恒中性(不生效)。
//
// 【字号即时生效·真机返工】SD 字体下 SdCardFontSystem::resolveFontId 忽略字号参数(manager
//   只装一个按旧 fontPointSize 选好的实例), "先暂存退出再重排"预览与正文都不会变。故字号
//   选中即生效(设置页 applySize 同款): 直写字号目标 + RenderLock + ensureLoaded 换装新字号
//   实例 → 预览下一帧真变化, 退出后阅读器重排即得新字号。版式 6 项仍走暂存(preview 值直接
//   用暂存量, 退出 diff 回写)。
//
// 【内存】版式页内仅若干 uint8 暂存 + 字号列表 vector; ensureLoaded 换装是"先释放旧实例
//   再载新"的顺序换, 峰值 ≈ 单实例占用, 无双份叠加。
//
// 【交互·v10 两级导航·2026-11-26 用户指令】整页分两层:
//   ① 一级菜单层(进来默认, 光标在 tab 上): 左/右/上/下 四键都在四个 tab(字体/字号/布局/样式)
//      上移动(上=左, 下=右, 环绕); Confirm 进入该 tab 的二级菜单。
//   ② 二级列表层: 左/右/上/下 四键都在选项间移动(上=左, 下=右, 环绕, 长按连续滚动);
//      Confirm 激活当前选项(字体=立即应用/字号=选中即生效/行距=弹窗/样式=开关/其余=循环档);
//      Back 先退回一级菜单, 一级层再按 Back 才退出面板。
//   触摸/滑动同语义(点 tab=进该页列表, 点行=激活; 滑动走 navMove 同路由)。
//   【Back 泄漏修复】一级层 Back 按下沿挂起 pendingCommit_, 等释放帧再 commitAndClose ——
//   释放沿在本页消费, 绝不泄漏给阅读器(阅读菜单页 pendingJumpPage_ 同款范式)。
// 【预览·v7 用户指令】预览区走阅读引擎(ParsedText, 设置页预览同款): 行距/字间距/
//   段落缩进/对齐/页边距全部真实体现。
//
// 【v8·2026-11-26 用户指令·四 tab 化】面板扩成 4 个 tab(用户指令"本书字体/样式并进文字设置"):
//   ① 字体 —— 全卡 .font 分片扫描列表(原阅读菜单"本书字体"= Book 模式 MyFontsActivity 的
//      能力整体并入; 菜单项已删)。选中立即生效: 组装整套 BookStylePref 记录写本书
//      bookstyle.bin sidecar + SETTINGS.bookStyle 覆盖 + injectFamilyFromPath + ensureLoaded,
//      预览即时换字体; "跟随全局"(条目 0, 仅本书档案存在时显示) = 只清字体、版式仍归本书;
//      "简体中文"(条目 1, 注册表里的中文家族) —— 默认配置用的就是它, 分档 .cpfont 扫不到。
//      字体变更计入 layoutChanged → 退出面板触发章节重建(spec.fontId 变 → SCT 自动失效)。
//   ② 字号 —— 行高 42→52(用户指令"上下内边距增加 5", 即上下各 +5px)。
//   ③ 布局 —— 6 行(行高红线 42; 词间距行已按用户指令移除)。
//   ④ 样式 —— 专注阅读 + 断字 两个开关(原主设置"样式"tab 四项中仅这两项可实现:
//      内嵌样式已删、文字抗锯齿硬件无解)。本书模式写本书档案, 全局模式写 SETTINGS。
//   【v9·2026-11-26 用户指令】字号 tab 隐藏 12pt 及以下档(CJK 12pt 笔画粘连不可读,
//      字体系统自身下限即 14pt); 已存 12pt 的设备列表内无选中行, 重选即写回。
class TextSettingsPanelActivity final : public Activity {
 public:
  // bookStyle/bookCachePath: [2026-11-26 本书样式] 本书覆盖指针(EPUB 阅读器传入
  //   SETTINGS.bookStyle 的地址)与本书缓存目录。覆盖激活时: 面板快照源/回写目标/字号目标
  //   全部切换到本书记录, 提交时整套写回本书 bookstyle.bin sidecar(不动全局/不落盘 NVS);
  //   未激活(或 nullptr, 设置页路径)走既有全局行为。【非 const】本书模式要直写字段
  //   (字号即时生效/字体 tab 组装档案/提交回写), const 会导致 uint8_t& 绑定丢限定符编译失败。
  explicit TextSettingsPanelActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                     const SdCardFontRegistry* fontRegistry,
                                     CrossPointSettings::BookStyleOverride* bookStyle = nullptr,
                                     const char* bookCachePath = nullptr);

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool handleHomeGesture() override;

 private:
  enum Tab : uint8_t { TAB_FONT = 0, TAB_SIZE = 1, TAB_LAYOUT = 2, TAB_STYLE = 3 };
  static constexpr uint8_t kTabCount = 4;
  // 布局页固定 6 项(行序与 getItemValue/activateCursorRow 严格一致)。
  //   [2026-11-26 用户指令"文字设置里的布局的词间距不要了, 移除掉, 不要生效"] 原 7 项,
  //   删掉「词间距」行 → 6 项(行距/字间距/段间距/段落缩进/对齐/页边距)。
  static constexpr uint8_t kLayoutRows = 6;
  // 样式页 2 项: 专注阅读 / 断字。
  static constexpr uint8_t kStyleRows = 2;
  // 行高: [2026-11-28 用户指令] 四 tab 统一 52(布局/样式页对齐字号页的上下内边距与行间隙;
  //   字体页此前已按用户指令升到 52)。kDefaultRowPitch(42) 停用保留(旧布局页行高, 备查)。
  static constexpr int kSizeRowPitch = 52;
  static constexpr int kDefaultRowPitch = 42;  // 已停用: 见 rowPitchForTab() 注释
  // 字体 tab 全卡扫描参数(与 MyFontsActivity 同口径): 上限 32 条 ≈10KB 堆峰值安全;
  // 深度 5; 单拍 25ms 分片(拍间回主循环喂狗); 结果页 1s 节流重绘防 e-ink 狂闪。
  static constexpr int kMaxScannedFonts = 32;
  static constexpr int kMaxScanDepth = 5;
  static constexpr uint32_t kScanTickBudgetMs = 25;
  static constexpr uint32_t kScanUiIntervalMs = 1000;

  // 字体 tab 一个条目: 显示名 + SD 绝对路径; isFollowGlobal = 条目0「跟随全局」(仅本书
  // 档案存在时生成); missing = 路径指向的文件已不存在(选中时弹"文件缺失")。
  struct FontEntry {
    std::string name;
    std::string path;
    // 字体家族名。显示名与家族名不一定相同(「简体中文」条目的显示名是文案, 家族名才是
    //   NotoSansSC 这类真家族名) —— 选中判定与建档一律以家族名为准。
    std::string familyName;
    bool isFollowGlobal = false;
    bool missing = false;
  };
  // 扫描目录任务(递归深度随行携带, MyFontsActivity::DirTask 同款)。
  struct DirTask {
    std::string path;
    int depth;
  };

  // 退出: 版式 6 项 + 样式 2 项逐项 diff + 字号/字体已即时生效(sizeChanged_/fontChanged_),
  //   任一变化 → 回写 + 落盘(sidecar/NVS) + 回传 layoutChanged。
  void commitAndClose();
  void closeCancelled();
  // 切换 tab(direction +1/-1, 四 tab 环绕), 光标钳到新列表末行内。
  void switchTab(int direction = 1);
  // 选项间移动 delta(+1=下一项/-1=上一项), 环绕。
  void moveCursor(int delta);
  // [2026-11-28 滚动] 光标移动/翻页后把视口偏移钳回"光标所在行可见"(不滚动时零动作)。
  void followCursor();
  // [v10 两级导航] 四方向键统一入口: 一级菜单层移动 tab 光标(switchTab), 二级列表层移动
  //   行光标(moveCursor)。上/左 = -1, 下/右 = +1(用户指令"上对应左, 下对应右")。
  void navMove(int delta);
  void paintUnderlyingContent();
  // 各区几何(标题带/预览框/标签栏/列表), paint 与 loop 触摸命中共用同一份计算。
  struct Geometry {
    int previewTop = 0;
    int previewHeight = 0;
    int tabTop = 0;
    int tabHeight = 0;
    int listTop = 0;
    int listBottom = 0;  // [2026-11-28 滚动] 列表区绘制下界(按钮提示条上沿-4), paint 与 loop 触摸/翻页共用
    int rowPitch = 0;
    int contentLeft = 0;
    int contentWidth = 0;
    int screenWidth = 0;
  };
  Geometry computeGeometry() const;
  // 当前 tab 的选项行数。
  int rowCount() const;
  // [2026-11-28 滚动] 当前 tab 视口能完整画下的行数((listBottom-listTop)/rowPitch 向下取整, 至少 1)。
  int visibleListRows(const Geometry& g) const;
  // 当前 tab 行高([2026-11-28] 四 tab 统一 52 —— 布局/样式对齐字号页, 见 rowPitchForTab)。
  int rowPitchForTab() const;
  // 激活选项行(字体行=立即应用+ensureLoaded 换装; 字号行=选中即生效+SD 换装; 行距行=弹窗;
  // 样式行=开/关切换; 其余=循环下一档)。
  void activateCursorRow(int row);
  // 行右侧当前值文本(row 为当前 tab 内 0-based 选项行; 空串=无值)。
  const char* getItemValue(int row);

  // ---- 字体 tab: 全卡 .font 分片扫描(移植自 MyFontsActivity, 口径一致) ----
  void startFontScan();   // 开始扫描(根目录 + /.fonts 显式入栈)
  void fontScanTick();    // 推进一个扫描分片(≤25ms), 拍末喂狗; 完成时转 finishFontScan
  void finishFontScan();  // 收尾: 关句柄 + 清栈 + 排序 + missing 标记 + 重绘
  // 立即应用一个字体条目(跟随全局=删档案回落; 普通=组装整套记录写 sidecar + 覆盖 + 换装)。
  void applyFontEntry(int idx);
  // 按当前生效字体家族重建字号档列表(构造时一次 + 换字体后一次): 字号档必须跟着家族走,
  //   否则换字体后字号页仍是旧家族的档, 用户在新字体下选旧档 → loadFamily 吸附到别档,
  //   表现为"字号选不中"。家族口径 = SETTINGS.effSdFontFamily()。
  void rebuildSizes();
  // 字体条目选中判定: 本书档案存在 → 路径精确匹配; 未激活 → 无选中项(都可选)。
  bool isFontEntrySelected(const FontEntry& e) const;

  const SdCardFontRegistry* fontRegistry_;
  // [2026-11-26 本书样式] 本书覆盖上下文(nullptr/未激活 = 全局模式)。非 const: 本书模式直写。
  CrossPointSettings::BookStyleOverride* bookStyle_ = nullptr;
  std::string bookCachePath_;
  // 是否处于"本书样式"模式(覆盖激活): 快照源/回写目标/字号目标按此分派。
  bool bookMode() const { return bookStyle_ != nullptr && bookStyle_->active; }
  // [2026-11-26 懒建档·用户指令"每本书独立, 没配置的书按默认"] 是否处于【本书会话】:
  //   面板从阅读器拉起且带了本书缓存目录。区别于 bookMode()(active 语义):
  //   无 sidecar 的书 active=false, 旧逻辑会把字号/版式写进【全局 NVS】→ 串书
  //   (真机实证: EPUB 里改 18pt → 全局被污染 → TXT 跟着变)。
  //   修改入口一律走 inBookSession() + ensureBookRecord(): 首次修改先为本书建档
  //   (种子 = 当前全局值), 之后全部写本书记录/sidecar, 绝不碰全局。
  bool inBookSession() const { return bookStyle_ != nullptr && !bookCachePath_.empty(); }
  // [2026-11-26 懒建档] 本书会话中首次修改时建档: inactive → 以当前全局值为种子激活本书
  //   覆盖(active=true), 后续修改全部落本书记录。幂等: 已激活时零动作。
  void ensureBookRecord();
  // 版式暂存快照(构造时从生效来源拷贝: 本书模式=本书记录, 全局模式=SETTINGS; 退出 diff 后才回写)。
  // 字号不暂存(即时生效, 本书模式直写 bookStyle_->fontPointSize)。
  uint8_t pendingLineSpacing_;    // 行距档位 0..6(倍数档, 语义见 CrossPointSettings.h)
  uint8_t pendingLetterSpacing_;  // 字间距档位 0..4 → 每字间距 0(默认)/1/2/3/4 px
  uint8_t pendingParaSpacing_;    // 段间距三档 [v7.2] 0 紧凑(无额外) / 1 标准(段尾+半行) / 2 宽松(+全行)
  uint8_t pendingIndent_;         // 段落缩进档位 0..4 → 首行缩进 0/2/4(默认)/6/8 字
  uint8_t pendingAlignment_;
  uint8_t pendingMargin_;
  // [v8 样式 tab 暂存] 0/1, 构造时从生效来源拷贝, 退出 diff 回写(引擎字段落由 spec 承载)。
  uint8_t pendingFocus_ = 0;  // 专注阅读
  uint8_t pendingHyph_ = 0;   // 断字
  // 字号本次会话是否改过(即时生效已直写目标; commit 据此落盘 + 置 layoutChanged)。
  bool sizeChanged_ = false;
  // [v8 字体 tab] 本次会话换过字体(已即时生效+sidecar 已写) → commit 置 layoutChanged
  //   触发章节重建(spec.fontId 变 → SCT 缓存自动失效)。
  bool fontChanged_ = false;
  // Back 按下沿挂起: 等释放帧再提交退出(防释放沿泄漏给阅读器, 见类注释)。
  bool pendingCommit_ = false;
  // 行距 7 档百分比选择弹窗(设置页 OptionPopup 同组件; 激活期独占输入与绘制)。
  OptionPopup optionPopup_;
  // 当前字体家族实际支持的字号(升序; 构造时取一次, 页生命周期持有)。
  std::vector<uint8_t> sizes_;

  // [v8 字体 tab] 全卡扫描状态(fontEntries_ 与渲染任务互斥, MyFontsActivity entriesMutex_ 同款)。
  std::vector<FontEntry> fontEntries_;
  std::vector<DirTask> dirStack_;
  // 「简体中文」条目的家族名(注册表解析, 空 = 卡上没有中文字体家族)。
  //   扫描时用它给同家族的 .font 条目去重(同一家族只列一行)。
  std::string scFamily_;
  std::mutex fontEntriesMutex_;
  bool fontScanning_ = false;
  bool curDirOpen_ = false;
  bool scanCapped_ = false;
  bool scanListDirty_ = false;
  HalFile curDir_;  // 当前打开的目录句柄(分片间保持, 完成时关闭)
  std::string curDirPath_;
  int curDirDepth_ = 0;
  uint32_t lastScanUiMs_ = 0;

  // [v8 用户指令] 默认选中"字体"(首个 tab)。
  //   [v10 两级导航] 进面板落在【一级菜单层】: 光标 = 字体 tab, 列表区只作预览(不画行光标),
  //   Confirm 后才进入二级列表(navInList_=true, 行光标出现)。
  uint8_t activeTab_ = TAB_FONT;
  bool navInList_ = false;  // false=一级菜单层(光标在 tab 上) / true=二级列表层(光标在选项行上)
  int cursor_ = 0;  // 光标: 当前 tab 内 0-based 选项行(二级列表层用; 进列表保持原位, 已钳在行数内)
  // [2026-11-28 滚动] 列表视口首行的真实行号(0=不滚动)。行数超过可视行数的 tab(字体扫描
  //   最多 32 条 / 字号档也可能超屏)滚动展示: 按键移动光标自动跟随, 触摸行号 + 偏移映射
  //   真实行, 滑动上下 = 翻视口页; 行数装得下的 tab 偏移恒 0(几何与旧版逐字节一致)。
  int listScrollOffset_ = 0;
  ButtonNavigator buttonNavigator;
  mutable std::string valueBuf_;  // 行右侧动态值缓冲("N pt"/数字), 每帧复用避免逐行分配
};
