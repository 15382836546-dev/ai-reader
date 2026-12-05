#pragma once

#include <GfxRenderer.h>
#include <HalStorage.h>  // HalFile —— 分片扫描跨 loop 拍持有的"当前目录"句柄
#include <I18n.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "components/OptionPopup.h"
#include "util/ButtonNavigator.h"

class MappedInputManager;

// MyFontsActivity.h — 设置 → 我的字体 列表页([2026-11-24 用户拍板] 扫描式重构)。
//   列表构成:
//     · 条目 0 恒为「简体中文」(出厂/未选择时的默认字体): SD 卡受管目录(/.fonts、/fonts)
//       里评分最高的中文字体家族(名字含 sc/chinese > cjk, 与 SdCardFontSystem 自动选字体
//       同口径), 副行显示其 .font/.cpfont 文件路径; 卡上没有中文字体家族时副行显示
//       「内置字体」+ 值列「缺失字体」, 选中它 = 清除 SD 字体设置回落 flash 内置简体。
//     · 条目 1..N = 全卡递归扫描出的 .font 字体包: 主行 = 文件名去扩展名(家族名),
//       副行 = SD 绝对路径。上限 32 条, 深度 5, 跳过隐藏/系统目录(除 /.fonts 显式入栈)
//       与 /Cloud 中转目录。
//   当前选中判定([2026-11-24 用户口径] "记录的路径和当前的显示一致"): 非默认条目按
//     SETTINGS.sdFontFamilyPath 与条目路径精确匹配; 默认条目在 sdFontFamilyName 为空
//     (出厂/未选)或名字匹配其中文字体家族时视为选中, 行尾画 10px 黑方块标记。
//   扫描防卡死(恢复出厂 TWDT 教训, 见 BookCacheUtils.cpp:160 / FontInstaller.cpp:338):
//     不做一次性阻塞遍历 —— loop() 每拍推进一个 ~25ms 分片(显式目录栈非递归, 拍末
//     resetTaskWatchdogIfSubscribed 喂狗), 分片之间持续回主循环, 其它任务照常调度;
//     扫描期间每拍优先处理输入, Back 立即取消扫描并退出页面; 结果页每秒节流重绘。
//   交互: 短按(Confirm/触摸点行) → 弹"切换为此字体?"确认框, 确认后写 SETTINGS(名字+路径
//     成对)+ injectFamilyFromPath(路径不在注册表时补注入) + ensureLoaded 即时生效(不重启);
//     Back 返回设置页。(原 8 条激活登记表不再作为列表数据源, recordSdFontHistory 照常
//     登记但本页不读; 长按菜单随登记表一并移除。)
//
// [2026-11-26 本书字体·Book 模式] forBook=true 时由阅读菜单"本书字体"拉起(传本书缓存目录):
//   · 条目 0 改为「跟随全局」(非 CJK 默认条目): 选中 = 删本书 bookstyle.bin + 清 RAM 覆盖回落全局;
//   · 条目 1..N 数据源不变(同款全卡 .font 分片扫描, 参考"我的字体"取字体的方式);
//   · 选中写本书 bookstyle.bin sidecar(ProgressFile 原子写, 整套排版: 字体+字号+布局+样式)
//     + 置 SETTINGS.bookStyle RAM 覆盖 + injectFamilyFromPath + ensureLoaded
//     —— 【绝不】写全局 sdFontFamily*/登记表/落盘 NVS;
//   · 当前选中判定: 覆盖未激活 → 条目 0; 否则按 SETTINGS.bookStyle.path 精确匹配;
//   · Back 回传 BookFontResult{changed} 给阅读器(变了才触发章节重建)。
class MyFontsActivity final : public Activity {
 public:
  // forBook + bookCachePath: 本书字体模式(见类注释 Book 模式段)。缺省 = 全局"我的字体"模式。
  explicit MyFontsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const bool forBook = false,
                           const std::string& bookCachePath = "")
      : Activity("MyFonts", renderer, mappedInput), forBook_(forBook), bookCachePath_(bookCachePath) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  // 一条列表条目: 显示名 + SD 绝对路径 + 选中态派生所需的家族名
  struct Entry {
    std::string name;        // 主行显示名(条目0=简体中文; 其它=文件名去 .font 扩展名)
    std::string path;        // SD 绝对路径(条目0 无卡上中文字体时为空 = 内置字体)
    std::string familyName;  // 注册表家族名(条目0 命中卡上中文字体时非空; 其它=name)
    bool isDefault = false;  // 条目0: 简体中文(默认/内置回退)
    bool missing = false;    // 路径指向的文件已不存在(整行置灰 + 值列"文件缺失")
  };
  struct DirTask {
    std::string path;
    int depth;
  };

  void buildDefaultEntry();        // 生成条目0(简体中文), 追加到 entries_ 队首
  void startScan();                // 开始全卡 .font 分片扫描(根目录 + /.fonts 显式入栈)
  void scanTick();                 // 推进一个扫描分片(~25ms 预算), 拍末喂狗
  void finishScan();               // 扫描收尾: 关句柄 + 清栈 + 排序 + 选中钳位 + 重绘
  void abortScan();                // 用户按 Back 取消扫描: 清状态但不重绘(马上退出页面)
  bool isEntrySelected(const std::vector<Entry>& rows, int idx) const;  // 当前选中判定(路径精确匹配口径, 见类注释)
  void confirmSwitch(int idx);     // 弹"切换为此字体?"确认框(默认高亮取消, 防误触)
  void applySelection(int idx);    // 真正执行切换: 写设置 + 补注入 + ensureLoaded 即时生效
  void drawPageContent();          // 整页背景绘制(header+扫描态/列表+按键提示), 供弹框覆盖帧共用

  // [2026-11-26 本书字体·Book 模式]
  const bool forBook_ = false;          // true = 本书字体模式(选择写 sidecar+RAM 覆盖, 不动全局)
  const std::string bookCachePath_;     // 本书缓存目录(bookstyle.bin sidecar 所在, Epub::getCachePath())
  bool bookFontChanged_ = false;        // 本次会话内改过本书字体(Back 时经 BookFontResult 回传)

  ButtonNavigator buttonNavigator;
  OptionPopup switchPopup_;        // "切换为此字体?"确认框
  int pendingSwitchIndex_ = -1;

  int selectedIndex = 0;
  std::vector<Entry> entries_;     // entries_[0] 恒为简体中文默认条目
  // [2026-11-24 并发修复] entries_ 的跨任务保护:
  //   扫描在【loop 任务】里跑(push_back 触发 vector 重分配 + 收尾 sort 重排), 列表绘制在
  //   【渲染任务】里读 —— 两线程并发时渲染会读到撕裂的 vector: 条目名/路径变成空串(表现为
  //   "只有线框没有字"的空行)、行序错乱(第一行显示成别的字体)。
  //   约定: 写入方(scanTick/finishScan)在锁内改; 读取方(drawPageContent)在锁内拷一份快照,
  //   锁外绘制(绘制 ~60ms, 不该把扫描堵住)。临界区都是微秒级的 vector 操作。
  mutable std::mutex entriesMutex_;

  // 分片扫描状态(防 TWDT 卡死 + 扫描中可按键退出)
  bool scanning_ = false;
  bool scanCapped_ = false;        // 达到条目上限提前收尾
  bool scanListDirty_ = false;     // 本拍新增了条目(用于结果页节流重绘)
  uint32_t lastScanUiMs_ = 0;      // 上次扫描页重绘时刻(ms, 节流 e-ink 刷新)
  std::vector<DirTask> dirStack_;  // 待扫描目录栈(显式栈代替递归, 防栈溢出)
  HalFile curDir_;                 // 当前正在遍历的目录句柄(跨 loop 拍持有)
  std::string curDirPath_;         // 当前目录绝对路径
  int curDirDepth_ = 0;            // 当前目录深度(根 = 0)
  bool curDirOpen_ = false;        // curDir_ 是否持有有效句柄
};
