#include "MyFontsActivity.h"

#include <Arduino.h>          // millis() —— 分片扫描预算与结果页节流重绘
#include <HalStorage.h>       // Storage.ready()/open()/exists —— SD 挂载检查与目录遍历
#include <Logging.h>

#include "CrossPointSettings.h"
#include "I18nKeys.h"
#include "MappedInputManager.h"
#include "SdCardFontSystem.h"  // 全局 sdFontSystem: registry().injectFamilyFromPath + ensureLoaded
#include "activities/ActivityResult.h"  // [2026-11-26 本书样式] BookFontResult 回传
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookStylePref.h"  // [2026-11-26 本书样式] 本书 bookstyle.bin sidecar 读写
#include "util/TaskWatchdog.h"  // resetTaskWatchdogIfSubscribed() —— 扫描分片拍末喂狗

#include <cctype>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <algorithm>
#include <string>

namespace {

// 列表行高: 两行内容(家族名 14 号 + 路径小字 12 号)。
//   【推导】drawList 两行排版(subtitleGapOverride=20, 垂直居中块): 14pt CJK 标题行高 ~42px +
//   标题-路径间距 20px + 12 号路径行高(中文回退 ~36px) = ~98px 块高; rowH=120 时块上下各留
//   ~11px 边距(相对相框边各 ~7px) —— [2026-11-24 用户需求] 标题与路径间距从原来的 ~32px 收窄
//   到 20px, 省下的空间变成相框边上的留白(标题/路径不再压着相框边)。两行不重叠且永不叠字。
constexpr int kMyFontsRowHeight = 120;
// 与 LyraTheme::drawList 选中线框相同的圆角半径(cornerRadius), 浅框/深框两套同几何。
constexpr int kFrameCornerRadius = 12;
// "当前字体"标记: 实心圆半径(px), 画在当前条目行右侧垂直居中。
constexpr int kMarkerRadius = 6;
// [2026-11-24 行间隙] 相邻行线框之间的留白(px): 帧高 = 行高 - 间隙, 垂直居中,
//   相邻两帧之间正好空出 kFrameGap 的白, 线框不再首尾相贴。
constexpr int kFrameGap = 8;
// 圆点距右框线的内缩(px): 与文字内边距同款 8px, 圆点收进线框内不贴边。
constexpr int kDotRightInset = 8;

// 【作用】浅色圆角线框(棋盘格抖动描边): 1-bit 墨水屏没有真灰度, "浅"用 (x+y)%2 抖动模拟。
//   几何与 LyraTheme::drawList 选中深框完全同源(同 x/y/w/h/圆角), 选中行由 drawList 画深框,
//   其余行画本浅框, 形成"浅框全列表 + 深框仅选中"的层级。
// 【入参】renderer/x/y/w/h = 行线框矩形; radius = 圆角半径。 【返回值】无。
void plotLightRoundedRect(const GfxRenderer& renderer, int x, int y, int w, int h, int radius) {
  const int x1 = x + w - 1;
  const int y1 = y + h - 1;
  const int r = radius;
  if (w <= 0 || h <= 0 || r <= 0) return;
  // 直边区: 左右两条竖边 + 上下两条横边(跳过圆角段, 圆角由四段 1/4 圆弧补齐)
  for (int py = y + r; py <= y1 - r; ++py) {
    if ((x + py) % 2 == 0) renderer.drawPixel(x, py, true);
    if ((x1 + py) % 2 == 0) renderer.drawPixel(x1, py, true);
  }
  for (int px = x + r; px <= x1 - r; ++px) {
    if ((px + y) % 2 == 0) renderer.drawPixel(px, y, true);
    if ((px + y1) % 2 == 0) renderer.drawPixel(px, y1, true);
  }
  // 四角 1/4 圆弧: 圆心距角点 r 处, dy ∈ [0, r], dx = round(sqrt(r²-dy²))
  const auto arc = [&](int cx, int cy, bool left, bool top) {
    for (int dy = 0; dy <= r; ++dy) {
      const int dxSq = r * r - dy * dy;
      const int dx = (dxSq > 0) ? static_cast<int>(std::lround(std::sqrt(static_cast<double>(dxSq)))) : 0;
      const int px = left ? cx - dx : cx + dx;
      const int py = top ? cy - dy : cy + dy;
      if ((px + py) % 2 == 0) renderer.drawPixel(px, py, true);
    }
  };
  arc(x + r, y + r, true, true);     // 左上
  arc(x1 - r, y + r, false, true);   // 右上
  arc(x1 - r, y1 - r, false, false); // 右下
  arc(x + r, y1 - r, true, false);   // 左下
}

// 【作用】实心圆(逐行 fillRect 条带): cy+dy 行的半宽 = round(sqrt(r²-dy²)),
//   从 -r 到 +r 逐行画宽 2*half+1 的条带拼成实心圆。"当前字体"右侧圆形标记用。
// 【入参】renderer/cx/cy = 圆心; radius = 半径。 【返回值】无。
void drawFilledCircle(const GfxRenderer& renderer, int cx, int cy, int radius) {
  for (int dy = -radius; dy <= radius; ++dy) {
    const int half = static_cast<int>(std::lround(std::sqrt(static_cast<double>(radius * radius - dy * dy))));
    renderer.fillRect(cx - half, cy + dy, half * 2 + 1, 1, true);
  }
}

// [2026-11-24 全卡扫描] 分片扫描参数:
//   上限 32 条 × (name+path+family 三个 std::string) ≈ 10KB 堆峰值 —— 301KB DRAM 无 PSRAM
//   下安全; 到上限即停止扫描(提前 finishScan), 同时把大卡扫描时间框死。
constexpr int kMaxScannedEntries = 32;
// 目录递归深度上限(根 = 0): 字体放太深的目录直接放弃, 防极端目录树拖长扫描。
constexpr int kMaxScanDepth = 5;
// 单拍扫描时间预算(ms): 拍内尽量多吃目录条目, 超预算立即返回主循环 —— 分片之间其它任务
//   照常调度, 且 loop 每拍先处理按键, 这是"遍历过程支持按键退出"与防 TWDT 卡死的根基。
constexpr uint32_t kScanTickBudgetMs = 25;
// 扫描结果页重绘节流(ms): e-ink 每次推屏都可见, 按秒节流避免扫描期间狂闪。
constexpr uint32_t kScanUiIntervalMs = 1000;

// 【作用】文件名后缀判断(大小写敏感, 与 SdCardFontRegistry::hasBundleExtension 同口径)。
bool endsWith(const char* s, const char* suffix) {
  const size_t len = strlen(s);
  const size_t suf = strlen(suffix);
  return len > suf && strcmp(s + len - suf, suffix) == 0;
}

// 【作用】"FamilyName.font" → "FamilyName"(去 .font 扩展名作为显示名/家族名,
//   与 injectFamilyFromPath 的 bundle 家族名口径一致)。
std::string stripFontExt(const char* name) {
  const size_t len = strlen(name);
  const size_t ext = strlen(".font");
  return std::string(name, len - ext);
}

// 【作用】家族名 CJK 评分(简体候选): 与 SdCardFontSystem::cjkFamilyPreferenceScore 同口径
//   (sc/chinese > cjk), 大小写不敏感。评分 ≤0 的家族不作为"简体中文"条目候选。
int cjkFamilyScore(const std::string& familyName) {
  std::string low = familyName;
  std::transform(low.begin(), low.end(), low.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (low.find("sc") != std::string::npos || low.find("chinese") != std::string::npos) return 3;
  if (low.find("cjk") != std::string::npos) return 2;
  return 0;
}

// 【作用】目录路径 + 条目名拼绝对路径: 根目录("/")不再产生 "//name" 双斜杠。
std::string joinPath(const std::string& dir, const char* name) {
  if (!dir.empty() && dir.back() == '/') return dir + name;
  return dir + "/" + name;
}

// 【作用】"只到文件夹"的路径: 截到最后一个 '/' 为止(含), 去掉内部文件名。
//   "/fonts/NotoSansSC/NotoSansSC_12.cpfont" → "/fonts/NotoSansSC/"
//   用于默认条目(简体中文)的副行 —— 内置字体的具体 .cpfont 文件名是内部实现细节,
//   对用户没有意义, 露出目录即可表达"这个字体来自哪"。(用户 2026-11-24 要求)
//   路径里没有 '/' 时原样返回(防御)。
std::string dirOnly(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  if (slash == std::string::npos) return path;
  return path.substr(0, slash + 1);
}

}  // namespace

void MyFontsActivity::onEnter() {
  Activity::onEnter();
  selectedIndex = 0;
  {
    // [2026-11-24 并发修复] 与渲染任务读侧互斥(onEnter 发生在首个渲染请求之前, 但仍走锁,
    //   避免将来改动引入竞态)。
    std::lock_guard<std::mutex> lock(entriesMutex_);
    entries_.clear();
  }
  buildDefaultEntry();  // 条目0 恒为「简体中文」
  // [2026-11-24 SD 挂载检查] 入口 SettingsActivity::case MyFonts 已过 requireSdCard(),
  //   这里兜底二次确认: 卡就绪才启动全卡扫描; 无卡(理论上不可达)仅显示默认条目,
  //   值列"缺失字体", 不做任何 SD 遍历。
  if (Storage.ready()) {
    startScan();
  } else {
    scanning_ = false;
    LOG_DBG("MyFonts", "SD not ready — default entry only, no scan");
  }
  requestUpdate();
}

// 【作用】生成条目0并追加为 entries_[0]。
//   全局模式(原行为) = 「简体中文」: 数据源 = sdFontSystem.registry()(开机/首页挂载后已
//   discover 的受管 /.fonts、/fonts 家族), 取评分最高的中文字体家族。
//   [2026-11-26 本书字体·Book 模式] 条目0 = 「跟随全局」: 不做 CJK 家族评分, 选中 =
//   删本书 bookstyle.bin + 清 RAM 覆盖回落全局字体。
// 【入参】无(读 sdFontSystem.registry() 与 SETTINGS)。 【返回值】无; 结果追加进 entries_。
void MyFontsActivity::buildDefaultEntry() {
  Entry def;
  def.isDefault = true;
  def.name = tr(STR_FONT_SC_CHINESE);

  if (forBook_) {
    def.name = tr(STR_BOOK_FONT_FOLLOW_GLOBAL);
    def.path.clear();
    def.familyName.clear();
    std::lock_guard<std::mutex> lock(entriesMutex_);
    entries_.push_back(std::move(def));
    return;
  }

  const SdCardFontFamilyInfo* best = nullptr;
  int bestScore = 0;
  for (const auto& fam : sdFontSystem.registry().getFamilies()) {
    const int score = cjkFamilyScore(fam.name);
    if (score > bestScore) {
      best = &fam;
      bestScore = score;
    }
  }
  if (best != nullptr && !best->files.empty()) {
    // 路径优先 .font bundle(条目即多字号整包), 退化取第一个文件(.cpfont 单字号)
    const SdCardFontFileInfo* picked = nullptr;
    for (const auto& f : best->files) {
      if (f.isBundle) {
        picked = &f;
        break;
      }
    }
    if (picked == nullptr) picked = &best->files.front();
    def.familyName = best->name;
    // [2026-11-24 用户拍板] 条目名恒为「简体中文」(家族名只用于选中匹配), 路径指向命中的
    //   中文字体家族(如 /fonts/NotoSansSC/...), 回落内置时路径留空。
    def.name = tr(STR_FONT_SC_CHINESE);
    def.path = picked->path;
    def.missing = !Storage.exists(def.path.c_str());
  }
  {
    std::lock_guard<std::mutex> lock(entriesMutex_);
    entries_.push_back(std::move(def));
  }
}

// 【作用】启动全卡 .font 分片扫描: 显式目录栈代替递归(防深目录栈溢出)。
//   根目录扫描会按隐藏规则跳过点目录, 受管隐藏根 /.fonts 必须显式入栈;
//   栈 LIFO → /.fonts 先于 "/" 被扫, 受管字体排在结果前列。
// 【入参】无。 【返回值】无。
void MyFontsActivity::startScan() {
  scanning_ = true;
  scanCapped_ = false;
  dirStack_.clear();
  dirStack_.push_back({"/", 0});
  dirStack_.push_back({"/.fonts", 1});
  curDirOpen_ = false;
  lastScanUiMs_ = millis();
}

// 【作用】推进一个扫描分片(≤kScanTickBudgetMs): 每拍由 loop() 调用一次, 拍间回主循环
//   —— 其它任务照常调度 + 拍末喂狗, 杜绝"恢复出厂式"长遍历 TWDT abort; 按键响应由
//   loop() 扫描分支保证(Back 立即退出)。
//   遍历规则: 跳过 '.'/'_' 开头的隐藏/macOS 资源文件与目录(含 .Trashes/.aireader/._*)、
//   "System Volume Information"; 只收 *.font 文件; 达到 kMaxScannedEntries 上限立即收尾。
//   [2026-11-24 用户反馈] /Cloud 不再整目录跳过 —— 用户会把字体放在 /Cloud/Book 下,
//   云端推送字体也落在 /Cloud/Font, 都必须扫到; 目录多就靠分片+条目上限兜底。
// 【入参】无。 【返回值】无; 结果追加进 entries_(条目0 之后)。
void MyFontsActivity::scanTick() {
  const uint32_t start = millis();
  scanListDirty_ = false;
  while (millis() - start < kScanTickBudgetMs) {
    // 无打开目录 → 从栈上弹一个; 栈空 = 扫描完成
    if (!curDirOpen_) {
      if (dirStack_.empty()) {
        finishScan();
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
      std::string child = joinPath(curDirPath_, name);
      // [2026-11-24 用户反馈] /Cloud 及其子目录(/Cloud/Book、/Cloud/Font)照常入栈扫描:
      //   用户会把 .font 放在 Cloud/Book 下, 云端推送字体落在 /Cloud/Font。
      if (curDirDepth_ + 1 <= kMaxScanDepth) {
        dirStack_.push_back({std::move(child), curDirDepth_ + 1});
      }
      continue;
    }
    if (!endsWith(name, ".font")) continue;
    Entry e;
    e.name = stripFontExt(name);
    e.path = joinPath(curDirPath_, name);
    e.familyName = e.name;
    // [2026-11-24 并发修复] push_back 会重分配 vector —— 必须与渲染任务的读互斥,
    //   否则渲染会读到撕裂数据(行名变空串/顺序错乱)。
    bool capped = false;
    {
      std::lock_guard<std::mutex> lock(entriesMutex_);
      if (static_cast<int>(entries_.size()) - 1 >= kMaxScannedEntries) {
        capped = true;
      } else {
        entries_.push_back(std::move(e));
      }
    }
    if (capped) {
      scanCapped_ = true;
      finishScan();
      return;
    }
    scanListDirty_ = true;
  }
  // [2026-11-24 防卡死] 拍末喂狗(与 FontInstaller 长拷贝同口径)。分片本身 ≤25ms,
  //   TWDT(5s) 理论上饿不着, 这里是双保险。
  resetTaskWatchdogIfSubscribed();
  // 结果页节流重绘: 本拍有新增且距上次推屏 ≥1s 才刷, 避免扫描期间 e-ink 狂闪。
  if (scanListDirty_) {
    const uint32_t now = millis();
    if (now - lastScanUiMs_ >= kScanUiIntervalMs) {
      lastScanUiMs_ = now;
      requestUpdate();
    }
  }
}

// 【作用】扫描收尾: 关目录句柄、清栈、(条目0 之后)按名字排序(与注册表字母序口径一致)、
//   选中下标钳位并推屏。
// 【入参】无。 【返回值】无。
void MyFontsActivity::finishScan() {
  if (curDirOpen_) {
    curDir_.close();
    curDirOpen_ = false;
  }
  dirStack_.clear();
  scanning_ = false;
  // [2026-11-24 并发修复] sort 会重排 vector 元素 → 与渲染任务的读互斥。
  {
    std::lock_guard<std::mutex> lock(entriesMutex_);
    if (entries_.size() > 1) {
      std::sort(entries_.begin() + 1, entries_.end(),
                [](const Entry& a, const Entry& b) { return a.name < b.name; });
    }
    if (selectedIndex >= static_cast<int>(entries_.size())) {
      selectedIndex = entries_.empty() ? 0 : static_cast<int>(entries_.size()) - 1;
    }
    LOG_INF("MyFonts", "Scan done: %u font(s)%s", static_cast<unsigned>(entries_.size() - 1),
            scanCapped_ ? " [capped]" : "");
    // [2026-11-24 排查"翻页空白行"] 逐条打印扫描结果: 若某条 name/path 为空或乱码,
    //   日志里一眼可见(对应列表上"有框无字"的行)。
    for (size_t i = 1; i < entries_.size(); ++i) {
      LOG_INF("MyFonts", "  [%u] name='%s' path='%s'", static_cast<unsigned>(i),
              entries_[i].name.c_str(), entries_[i].path.c_str());
    }
  }
  requestUpdate();
}

// 【作用】用户在扫描中按 Back: 取消扫描并复位状态(随即 finish() 退出, 无需重绘)。
// 【入参】无。 【返回值】无。
void MyFontsActivity::abortScan() {
  if (curDirOpen_) {
    curDir_.close();
    curDirOpen_ = false;
  }
  dirStack_.clear();
  scanning_ = false;
}

// 【作用】当前选中判定([2026-11-24 用户口径] "记录的路径和当前的显示一致"):
//   [2026-11-26 本书样式·Book 模式] 覆盖未激活 → 条目0(跟随全局)选中; 激活 → 扫描条目按
//   SETTINGS.bookStyle.path 与条目路径精确匹配(与全局模式的路径口径一致, 换个"当前记录"来源)。
//   全局模式: 非默认条目 = 条目路径与 SETTINGS.sdFontFamilyPath 精确相等;
//   默认条目(简体中文) = sdFontFamilyName 为空(出厂/未选 = 内置简体兜底), 或名字命中
//   其中文字体家族且路径一致/为空(开机自动选家族只写名字不写路径, 见 SdCardFontSystem
//   auto-select 分支 —— 两者都算选中)。
// 【入参】idx —— 条目下标。 【返回值】bool —— 是否当前选中。
bool MyFontsActivity::isEntrySelected(const std::vector<Entry>& rows, int idx) const {
  if (idx < 0 || idx >= static_cast<int>(rows.size())) return false;
  const Entry& e = rows[idx];
  if (forBook_) {
    if (e.isDefault) return !SETTINGS.bookStyle.active;
    return !e.path.empty() && strcmp(e.path.c_str(), SETTINGS.bookStyle.path) == 0;
  }
  if (e.isDefault) {
    if (SETTINGS.sdFontFamilyName[0] == '\0') return true;  // 出厂/未选 → 内置简体
    if (!e.familyName.empty() && e.familyName == SETTINGS.sdFontFamilyName &&
        (SETTINGS.sdFontFamilyPath[0] == '\0' || e.path == SETTINGS.sdFontFamilyPath)) {
      return true;
    }
    return false;
  }
  return !e.path.empty() && strcmp(e.path.c_str(), SETTINGS.sdFontFamilyPath) == 0;
}

void MyFontsActivity::loop() {
  // [2026-11-24 扫描分支] 扫描中每拍优先响应按键(Back 立即退出), 再推进一个分片。
  //   分片间持续返回主循环 → 输入/看门狗/其它任务都不会被长遍历饿死。
  if (scanning_) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      abortScan();
      finish();
      return;
    }
    scanTick();
    return;
  }

  // 确认弹框激活时独占输入(优先级高于列表导航, 与 FileBrowserActivity 同款结构)。
  if (switchPopup_.handleInput(mappedInput, [this] { requestUpdate(); })) return;

  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    // [2026-11-26 本书字体] Book 模式退出时回传 changed 标志: 阅读器据此决定是否重建章节。
    if (forBook_) {
      ActivityResult result;
      result.isCancelled = false;
      result.data = BookFontResult{bookFontChanged_};
      setResult(std::move(result));
    }
    finish();
    return;
  }

  const int count = static_cast<int>(entries_.size());
  if (count == 0) return;  // 防御分支: 正常流程条目0恒存在

  // 短按 Confirm(释放沿) → 弹"切换为此字体?"确认框
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    confirmSwitch(selectedIndex);
    return;
  }

  // 触摸/滑动/按键导航 —— 与 LanguageSelectActivity 同一套三源输入口径
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight =
      renderer.getScreenHeight() - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing;
  const int pageItems = std::max(1, contentHeight / kMyFontsRowHeight);

  int touchedRow = -1;
  const auto touch = mappedInput.rowTouch(touchedRow, contentTop, kMyFontsRowHeight, count, 0,
                                          renderer.getScreenWidth());
  if (touch == MappedInputManager::RowTouch::Down) {
    if (touchedRow >= 0 && selectedIndex != touchedRow) {
      selectedIndex = touchedRow;
      requestUpdate();
    }
    return;  // Consumed
  }
  if (touch == MappedInputManager::RowTouch::Tap && touchedRow >= 0) {
    selectedIndex = touchedRow;
    confirmSwitch(selectedIndex);
    return;
  }

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    turnListPage(selectedIndex, count, pageItems, true);
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    turnListPage(selectedIndex, count, pageItems, false);
    requestUpdate();
    return;
  }

  buttonNavigator.onNextRelease([this, count] {
    selectedIndex = ButtonNavigator::nextIndex(selectedIndex, count);
    requestUpdate();
  });
  buttonNavigator.onPreviousRelease([this, count] {
    selectedIndex = ButtonNavigator::previousIndex(selectedIndex, count);
    requestUpdate();
  });
  buttonNavigator.onNextContinuous([this, count, pageItems] {
    selectedIndex = ButtonNavigator::nextPageIndex(selectedIndex, count, pageItems);
    requestUpdate();
  });
  buttonNavigator.onPreviousContinuous([this, count, pageItems] {
    selectedIndex = ButtonNavigator::previousPageIndex(selectedIndex, count, pageItems);
    requestUpdate();
  });
}

// 【作用】弹"切换为此字体?"确认框(默认高亮取消防误触, 与文件浏览器字体切换同文案同结构)。
//   文件已缺失的条目不弹确认, 直接提示"文件缺失"后留在列表。
// 【入参】idx —— 待切换条目下标。 【返回值】无。
void MyFontsActivity::confirmSwitch(int idx) {
  if (idx < 0 || idx >= static_cast<int>(entries_.size())) return;
  Entry& e = entries_[idx];
  if (e.missing) {
    GUI.drawPopup(renderer, tr(STR_FILE_MISSING));  // drawPopup 默认 refresh=true, 立即推屏提示
    requestUpdate();                                // 随后恢复列表画面
    return;
  }
  pendingSwitchIndex_ = idx;
  const char* opts[] = {tr(STR_CANCEL), tr(STR_CONFIRM)};  // [取消, 确认], 默认高亮取消防误触
  switchPopup_.show(tr(STR_FONT_SWITCH_CONFIRM), opts, 2, /*currentIndex=*/0, [this](int sel) {
    if (sel == 1) applySelection(pendingSwitchIndex_);
    // sel==0 取消 → 弹框自动关闭, 留在列表
    requestUpdate();
  });
  requestUpdate();
}

// 【作用】真正执行切换, 不重启即时生效:
//   · 条目0(简体中文):
//       - 卡上命中中文字体家族 → 名字+路径成对写入 SETTINGS + 登记表登记 + inject +
//         ensureLoaded(与扫描条目同一链路);
//       - 卡上没有中文字体(缺失字体/无卡) → clearSdFontFamily() 清掉 SD 字体设置,
//         ensureLoaded 对空家族名自动 unloadAll 回落 flash 内置简体(见 SdCardFontSystem
//         ensureLoaded wantedFamily 为空的早退分支) —— 即"恢复出厂/没有的情况下默认简体中文"。
//   · 扫描条目: 与旧版一致 —— 名字+路径成对写入 SETTINGS 并落盘 → 路径不在注册表时补
//     注入虚拟家族(injectFamilyFromPath 幂等) → ensureLoaded 加载生效。
// 【入参】idx —— 待切换条目下标。 【返回值】无。
void MyFontsActivity::applySelection(int idx) {
  if (idx < 0 || idx >= static_cast<int>(entries_.size())) return;
  // 注意: 拷贝而非引用 —— 下方弹窗/popup 流程中 entries_ 不会重建, 但拷贝更稳。
  const Entry e = entries_[idx];

  // [2026-11-26 本书样式·Book 模式] 选择写本书 sidecar(bookstyle.bin)+ RAM 覆盖
  //   (SETTINGS.bookStyle 整套), 【绝不】碰全局 sdFontFamily*/登记表/NVS。即时生效走同一条
  //   inject+ensureLoaded 链。加载失败的降级(SD 换卡/文件缺失)由 SdCardFontSystem::ensureLoaded
  //   内部处理: 本书字体失败 → 运行时清覆盖回落全局, 本页无需兜底。
  //   建档语义: 选字体 = 给这本书建立自己的整套排版档案 —— 首次建档时排版字段取当前全局值
  //   快照(之后在文字设置面板里的修改只进本书档案); 已有档案则保留本书排版只换字体。
  if (forBook_) {
    if (e.isDefault) {
      // [2026-11-26 默认配置·语义对齐文字设置面板] 跟随全局 = 本书【字体】跟随全局,
      //   版式仍归本书(记录里 family/path 清空 = 本书覆盖的"跟随全局字体"态), 并落盘
      //   → 下次进书仍是跟随全局。旧语义(删整份档案)会让本书版式也退回全局, 且下次
      //   进书默认配置又回来, 与"跟随全局"的预期不符。
      if (SETTINGS.bookStyle.active && SETTINGS.bookStyle.family[0] == '\0') {
        GUI.drawPopup(renderer, tr(STR_SELECTED));
        requestUpdate();
        return;
      }
      if (!SETTINGS.bookStyle.active) {
        BookStylePref::applyToOverride(SETTINGS.bookStyle,
                                        BookStylePref::dataFromDefaults(&sdFontSystem.registry()));
        SETTINGS.bookStyle.active = true;
      }
      BookStylePref::Data fd = BookStylePref::dataFromOverride(SETTINGS.bookStyle);
      fd.family[0] = '\0';
      fd.path[0] = '\0';
      BookStylePref::write(bookCachePath_, fd);
      BookStylePref::applyToOverride(SETTINGS.bookStyle, fd);
      SETTINGS.bookStyle.active = true;
      sdFontSystem.ensureLoaded(renderer);
      bookFontChanged_ = true;
      std::string msg = std::string(tr(STR_FONT_SWITCHED)) + " " + tr(STR_BOOK_FONT_FOLLOW_GLOBAL);
      GUI.drawPopup(renderer, msg.c_str());
      requestUpdate();
      LOG_INF("MyFonts", "Book font follows global (%s)", bookCachePath_.c_str());
      return;
    }
    if (e.missing) {
      GUI.drawPopup(renderer, tr(STR_FILE_MISSING));
      requestUpdate();
      return;
    }
    const bool alreadyActive =
        SETTINGS.bookStyle.active && strcmp(e.path.c_str(), SETTINGS.bookStyle.path) == 0;
    if (alreadyActive) {
      GUI.drawPopup(renderer, tr(STR_SELECTED));
      requestUpdate();
      return;
    }
    // 组装整套记录: 排版字段 = 已有本书档案(激活态)否则当前全局快照; 字体字段 = 新选。
    BookStylePref::Data d =
        SETTINGS.bookStyle.active ? BookStylePref::dataFromOverride(SETTINGS.bookStyle)
                                  : BookStylePref::dataFromGlobals(SETTINGS);
    snprintf(d.family, sizeof(d.family), "%s", e.name.c_str());
    snprintf(d.path, sizeof(d.path), "%s", e.path.c_str());
    BookStylePref::write(bookCachePath_, d);
    BookStylePref::applyToOverride(SETTINGS.bookStyle, d);
    SETTINGS.bookStyle.active = true;
    // 路径不在注册表时补注入虚拟家族(幂等), 与全局"我的字体"原地激活同链路
    sdFontSystem.registry().injectFamilyFromPath(SETTINGS.bookStyle.family, SETTINGS.bookStyle.path);
    sdFontSystem.ensureLoaded(renderer);
    bookFontChanged_ = true;
    std::string msg = std::string(tr(STR_FONT_SWITCHED)) + " " + e.name;
    GUI.drawPopup(renderer, msg.c_str());
    requestUpdate();
    LOG_INF("MyFonts", "Book style switched to '%s' @ %s", e.name.c_str(), e.path.c_str());
    return;
  }

  if (e.isDefault) {
    if (!e.familyName.empty() && !e.path.empty() && !e.missing) {
      const bool alreadyActive =
          (e.familyName == SETTINGS.sdFontFamilyName) &&
          (strcmp(e.path.c_str(), SETTINGS.sdFontFamilyPath) == 0);
      if (alreadyActive) {
        GUI.drawPopup(renderer, tr(STR_SELECTED));
        requestUpdate();
        return;
      }
      snprintf(SETTINGS.sdFontFamilyName, sizeof(SETTINGS.sdFontFamilyName), "%s",
               e.familyName.c_str());
      snprintf(SETTINGS.sdFontFamilyPath, sizeof(SETTINGS.sdFontFamilyPath), "%s", e.path.c_str());
      SETTINGS.recordSdFontHistory(e.familyName.c_str(), e.path.c_str());
      SETTINGS.saveToFile();
      sdFontSystem.registry().injectFamilyFromPath(SETTINGS.sdFontFamilyName,
                                                   SETTINGS.sdFontFamilyPath);
      sdFontSystem.ensureLoaded(renderer);
    } else {
      // 卡上没有中文字体家族: 回落 flash 内置简体
      if (SETTINGS.sdFontFamilyName[0] == '\0') {
        GUI.drawPopup(renderer, tr(STR_SELECTED));
        requestUpdate();
        return;
      }
      SETTINGS.clearSdFontFamily();
      SETTINGS.saveToFile();
      sdFontSystem.ensureLoaded(renderer);  // 空家族名 → unloadAll 回内置(字号一并回内置集合)
    }
    std::string msg = std::string(tr(STR_FONT_SWITCHED)) + " " + e.name;
    GUI.drawPopup(renderer, msg.c_str());
    requestUpdate();
    LOG_INF("MyFonts", "Switched to default '%s' (family='%s' path='%s')", e.name.c_str(),
            e.familyName.c_str(), e.path.c_str());
    return;
  }

  if (e.missing) {
    GUI.drawPopup(renderer, tr(STR_FILE_MISSING));
    requestUpdate();
    return;
  }
  const bool alreadyActive = (e.name == SETTINGS.sdFontFamilyName) &&
                             (strcmp(e.path.c_str(), SETTINGS.sdFontFamilyPath) == 0);
  if (alreadyActive) {
    GUI.drawPopup(renderer, tr(STR_SELECTED));
    requestUpdate();
    return;
  }
  snprintf(SETTINGS.sdFontFamilyName, sizeof(SETTINGS.sdFontFamilyName), "%s", e.name.c_str());
  snprintf(SETTINGS.sdFontFamilyPath, sizeof(SETTINGS.sdFontFamilyPath), "%s", e.path.c_str());
  // 登记表 upsert+LRU 置顶照常登记(本页列表已不读它, 保留写侧与文件浏览器激活口径一致)
  SETTINGS.recordSdFontHistory(e.name.c_str(), e.path.c_str());
  SETTINGS.saveToFile();

  // [2026-11-23 原地激活] 扫描条目路径未注入过注册表时必须先补注入, 否则 findFamily
  //   找不到会把用户设置误清。injectFamilyFromPath 对已在注册表的家族自动跳过, 幂等安全。
  sdFontSystem.registry().injectFamilyFromPath(SETTINGS.sdFontFamilyName, SETTINGS.sdFontFamilyPath);
  sdFontSystem.ensureLoaded(renderer);

  std::string msg = std::string(tr(STR_FONT_SWITCHED)) + " " + e.name;
  GUI.drawPopup(renderer, msg.c_str());
  requestUpdate();
  LOG_INF("MyFonts", "Switched to font '%s' @ %s", e.name.c_str(), e.path.c_str());
}

void MyFontsActivity::render(RenderLock&&) {
  // 确认弹框激活: 背景列表 + 叠加弹框推屏(FileBrowserActivity 同款覆盖式绘制)
  if (switchPopup_.isActive()) {
    renderer.clearScreen();
    drawPageContent();
    switchPopup_.processRender(renderer, mappedInput);
    return;
  }

  renderer.clearScreen();
  drawPageContent();
  renderer.displayBuffer();
}

// 【作用】整页背景绘制(header + 扫描态/列表/空态 + 按键提示), 不含 displayBuffer —— 供
//   普通帧与弹框覆盖帧共用(弹框路径由 processRender 内部推屏)。
// 【入参】无。 【返回值】无。
void MyFontsActivity::drawPageContent() {
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const auto& metrics = UITheme::getInstance().getMetrics();

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_MY_FONTS));

  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight =
      pageHeight - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing;

  // [2026-11-24 并发修复] 本函数跑在【渲染任务】, 而扫描在【loop 任务】里改 entries_
  //   (push_back 重分配 / 收尾 sort 重排) —— 直接读会读到撕裂数据(行名变空串、顺序错乱,
  //   表现为"只有线框没有字"的空行)。故: 锁内拷快照, 锁外绘制(绘制 ~60ms 别把扫描堵住)。
  std::vector<Entry> rows;
  {
    std::lock_guard<std::mutex> lock(entriesMutex_);
    rows = entries_;
  }

  // [2026-11-24 扫描态] 分片扫描进行中: 居中提示 + 已发现计数(重绘已按秒节流, 见 scanTick)。
  //   期间按键由 loop() 扫描分支处理(Back 退出), 列表导航/确认暂不可用。
  if (scanning_) {
    const std::string hint =
        std::string(tr(STR_SCANNING_SD)) + " (" + std::to_string(rows.size() - 1) + ")";
    renderer.drawCenteredText(NOTOSANS_14_FONT_ID, pageHeight / 2, hint.c_str(), true);
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    return;
  }

  if (rows.empty()) {
    // 空态(防御分支: 正常流程条目0恒存在): 按屏宽折行后逐行水平居中、整体垂直居中
    const int hintFontId = NOTOSANS_14_FONT_ID;
    const char* hint = tr(STR_MY_FONTS_EMPTY);
    int y = pageHeight / 2;
    renderer.drawCenteredText(hintFontId, y, hint, true);
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    return;
  }

  const int count = static_cast<int>(rows.size());
  // 定位"当前激活字体"条目(与下方标记绘制、值列判定同一套匹配规则 isEntrySelected)
  int currentIdx = -1;
  for (int i = 0; i < count; ++i) {
    if (isEntrySelected(rows, i)) {
      currentIdx = i;
      break;
    }
  }
  // [2026-11-24 修复"选中框整体下移一行"] listPageStartOverride() 的返回值语义是:
  //   >=0 = 存在独立滑动视口, 用它; **-1 = 无独立视口, 按 selectedIndex 自行推导**
  //   (见 Activity::listPageStartOverride 注释)。之前把 -1 直接当页首传给自绘循环,
  //   循环从 i=-1 起步 → 所有自绘行框(浅/深)与"当前字体"圆点【整体下移一行】:
  //   深框落到列表末尾的空行、圆点落到下一条目的行(用户实机反馈"字体选择错位")。
  //   这里补上与 LyraTheme::drawList 内部完全同款的推导, 保证两套坐标系一致。
  int pageStart = listPageStartOverride(selectedIndex);
  if (pageStart < 0) {
    const int pageItems = std::max(1, contentHeight / kMyFontsRowHeight);
    pageStart = (selectedIndex / pageItems) * pageItems;  // selectedIndex=-1 时 C++ 向零截断 → 0
  }
  // [2026-11-24 线框自绘] selectedIndex 传 -1 抑制 drawList 内部选中深框(pageStart 仍按真实
  //   光标推导) —— 行框浅/深与行间隙由下方统一自绘, 保证同一套几何, 深浅框不叠加不变粗。
  //   drawList 对 -1 的处理: 选中框区间判断不命中(不画)、置灰/值列高亮的 i==selectedIndex
  //   恒假(与旧行为等价, 因为本页 highlightValue 本来就是 false)。
  GUI.drawList(
      renderer, Rect{0, contentTop, pageWidth, contentHeight}, count, /*selectedIndex=*/-1,
      // 主行: 名字 —— 钉死 14 号(名字与路径同字号太丑, 名字大一档)
      [&rows](int i) { return rows[i].name; },
      // 副行: SD 绝对路径; Book 模式条目0 = 当前全局字体名(跟随目标的直观反馈);
      //   全局模式默认条目只显示所在文件夹(隐藏内置 .cpfont 文件名), 无卡上中文字体时显示"内置字体"
      [&rows, this](int i) -> std::string {
        const Entry& e = rows[i];
        if (!e.isDefault) return e.path;
        if (forBook_) {
          return SETTINGS.sdFontFamilyName[0] != '\0' ? std::string(SETTINGS.sdFontFamilyName)
                                                      : std::string(tr(STR_BUILTIN_FONT));
        }
        if (e.path.empty()) return std::string(tr(STR_BUILTIN_FONT));
        return dirOnly(e.path);
      },
      nullptr,  // 无图标
      // 值列错误态: Book 模式条目0(跟随全局)无缺失概念恒空; 全局模式默认条目卡上无中文字体
      //   → "缺失字体"; 扫描条目文件缺失 → "文件缺失"。选中标记统一用图形圆点(见下方自绘),
      [this, &rows](int i) -> std::string {
        const Entry& e = rows[i];
        if (forBook_ && e.isDefault) return "";
        if (e.isDefault && e.familyName.empty()) return tr(STR_FONT_MISSING);
        if (e.missing && !isEntrySelected(rows, i)) return tr(STR_FILE_MISSING);
        return "";
      },
      // 值列不画任何线框
      false,
      // 缺失条目整行置灰(棋盘格抖动模拟灰字, 见 LyraTheme::drawList rowDimmed)
      [&rows](int i) { return rows[i].missing; },
      kMyFontsRowHeight, -1, -1,
      // 标题(名字)字号钉死 NOTOSANS_14 —— 与路径小字(UI_12)拉开层级
      NOTOSANS_14_FONT_ID, pageStart,
      // 值列字号钉死 UI_12(仅错误态文本; 中文仍回退 14 号, 错误态可接受)
      UI_12_FONT_ID,
      // [2026-11-24 路径灰化] 副标题(路径)画完做棋盘抖动变浅灰: 12 号已是设备最小字号,
      //   无法再小, 用灰度拉开路径与名字的层级。
      /*graySubtitle=*/true,
      // [2026-11-24 用户需求] 标题与路径间距 = 20px(两行块垂直居中, 省下的空间补给相框边上的
      //   留白 —— 标题/路径不再贴着相框上下边)。旧行为(贴顶+贴底)对其它列表无影响。
      /*subtitleGapOverride=*/20);

  // [2026-11-24 行框自绘 + 圆点] 行框(浅/深)与"当前字体"圆点统一在这里画:
  //   · 帧高 = 行高 - kFrameGap、垂直居中 → 相邻行线框之间留出 kFrameGap 白隙, 不再相贴;
  //   · 选中行画深色实线圆角框(drawRoundedRect), 其余行画棋盘抖动浅框(plotLightRoundedRect);
  //   · 圆点画在当前条目行线框内右端(右缘距右框线 kDotRightInset), 行垂直居中;
  //   · 行框几何与 LyraTheme::drawList 内部口径同源: 行 y = rect.y + (i-pageStart)*rowH;
  //     contentWidth 在多页时扣除滚动条宽度(scrollBarWidth + scrollBarRightOffset)。
  {
    // pageItems 与 LyraTheme::drawList 内部同款(max(1, rect.height / rowH)), 保证
    //   "本页可见行数"在两套坐标系里完全一致(否则分页边界会差一行)。
    const int pageItems = std::max(1, contentHeight / kMyFontsRowHeight);
    const int totalPages = (count + pageItems - 1) / pageItems;
    const int contentWidth =
        pageWidth - (totalPages > 1 ? (metrics.scrollBarWidth + metrics.scrollBarRightOffset) : 1);
    const int frameX = metrics.contentSidePadding;
    const int frameW = contentWidth - metrics.contentSidePadding * 2;
    const int lastVisible = std::min(count, pageStart + pageItems);
    for (int i = pageStart; i < lastVisible; ++i) {
      const int frameY = contentTop + (i - pageStart) * kMyFontsRowHeight + kFrameGap / 2;
      const int frameH = kMyFontsRowHeight - kFrameGap;
      if (i == selectedIndex) {
        renderer.drawRoundedRect(frameX, frameY, frameW, frameH, 1, kFrameCornerRadius, true);
      } else {
        plotLightRoundedRect(renderer, frameX, frameY, frameW, frameH, kFrameCornerRadius);
      }
    }
    if (currentIdx >= pageStart && currentIdx < lastVisible) {
      const int cx = frameX + frameW - 1 - kDotRightInset - kMarkerRadius;
      const int cy = contentTop + (currentIdx - pageStart) * kMyFontsRowHeight + kMyFontsRowHeight / 2;
      drawFilledCircle(renderer, cx, cy, kMarkerRadius);
    }
    // [2026-11-24 排查"字体选择错位"] 一行看清两套索引的关系:
    //   sel=光标(深框所在行) / cur=当前激活字体(圆点所在行) / pageStart=本页首行。
    //   修掉 pageStart=-1 之后, 浅框应逐行盖在 0..lastVisible-1 的文字行上,
    //   深框落在 sel 行、圆点落在 cur 行, 三者不再错位。
    LOG_DBG("MyFonts", "layout: count=%d sel=%d cur=%d pageStart=%d pageItems=%d last=%d rowH=%d",
            count, selectedIndex, currentIdx, pageStart, pageItems, lastVisible,
            kMyFontsRowHeight);
  }

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}
