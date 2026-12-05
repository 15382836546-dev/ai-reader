#include "TxtReaderActivity.h"

#include <BidiUtils.h>
#include "network/ReadProgressReporter.h"  // 阅读退出时关闭计时器并上报时长
#include "NvsStore.h"        // NvsStore::instance().setReopenFile(type, path): 静默重启前写续开记录 —— onExit 退不出 _prevFb 写 7/8/9(回 TXT 上一级界面); initializeReader 借帧构建写 11/12/13(重开本书)
#include "SilentRestart.h"   // silentRestart(): 软重启整理堆碎片; txtBuildRestartBudgetReset(): 重开命中完整缓存后清零 TXT 构建重启预算(目标=HOME / 重开本书)
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>        // 全局 display 对象: releasePrevFrameBuffer()(仅退出上报 OOM 时释放 52KB 差分基准, 给 wolfSSL 握手腾堆)
#include <HalStorage.h>
#include <SdCardFont.h>        // SdCardFont::reapTombstonesNow(): render 跳帧路径主动收割过期墓碑(2026-10-27 墓碑饿死修复)
#include <I18n.h>
#include <Serialization.h>
#include <Utf8.h>
#include <Arduino.h>  // millis(): 阅读时长统计 / 自动翻页节流 / toast 计时
#include "util/TaskWatchdog.h"  // resetTaskWatchdogIfSubscribed(): 长循环周期喂 TWDT; 仅当前任务已订阅才生效(render 任务未订阅时为静默 no-op, 不再打印 task not found)
#include "activities/ActivityResult.h"  // MenuResult / PageResult / ActivityResult / std::holds_alternative / std::get

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "MappedInputManager.h"
#include "ProgressFile.h"
#include "../../util/BookStylePref.h"  // [2026-11-26 本书样式] 本书 bookstyle.bin sidecar 双向转换
#include <Epub/hyphenation/Hyphenator.h>  // [2026-11-28 断句接入 TXT] EPUB 引擎的音节断行器(Liang 规则, FLASH 常量零堆常驻), 复用其断点查询
#include "ReaderUtils.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"  // [2026-11-11 空闲全卸载] onExit 调 sdFontSystem.unloadForIdle(renderer)
#include "components/UITheme.h"
#include "fontIds.h"

#include "TxtReaderBookmarksActivity.h"
#include "TxtReaderMenuActivity.h"
#include "TextSettingsPanelActivity.h"  // [2026-11-25] 阅读菜单"文字设置"面板(大小/版式)
#include "util/BookmarkUtil.h"
#include "util/TxtBookmarkFile.h"

#include <algorithm>
#include <cstring>  // strcmp: usedBookFont 判据(本书字体 vs 全局字体)
#include <esp_heap_caps.h>  // heap_caps_get_largest_free_block(MALLOC_CAP_8BIT): 查最大连续 DRAM 块(分配前闸门, 防 -fno-exceptions 下 OOM 直接 terminate)

namespace {
constexpr size_t CHUNK_SIZE = 8 * 1024;  // 8KB chunk for reading
// [2026-10-08] 已撤回收敛前的"_prevFb 释放/回收"方案: 释放 ~52KB 差分基准后堆碎片使其无法回收(用户明确指出),
//   故不再为远跳临时释放 _prevFb。改为打开前同步建完整索引(pre-build, 见 initializeReader), 远跳走直接分支,
//   全程保留 _prevFb 差分无闪。kJumpRebuildMinLargest 阈值常量随之删除(不再有判定点)。
// Cache file magic and version
constexpr uint32_t CACHE_MAGIC = 0x54585449;  // "TXTI"
constexpr uint8_t CACHE_VERSION = 10;         // [2026-11-28] v10: 断句(英文音节断行)接入 TXT ——
                                              //   开启断句后折行点变化(放不下的词按音节拆+行尾'-',
                                              //   不再整词下移), 旧索引 pageOffsets 已失配, bump 作废重建。
                                              //   v9: 跨页段落续行缩进误判修复 ——
                                              //   段首判定改"页起点前一字符是否换行", 旧索引
                                              //   (续页首行误加缩进)的 pageOffsets 折行点已偏,
                                              //   bump 作废重建。[2026-11-25] v8: 头追加 词间距/
                                              //   字间距/段落缩进 3 字节(v5 版式补齐, 三者都影响
                                              //   断行点), 行距槽改记 7 档 pct。
                                              //   v7: [2026-11-10] getTextAdvanceX 测量改恒路径+逐字取整(方案A),
                                              //   断行结果与旧测量不同 → 旧索引 pageOffsets 已失配, bump 作废重建。
                                              //   v6: [2026-09-29] UTF-16 断行修复后旧索引的 pageOffsets 是错位偏移,必须 bump 作废重建
                                              // (v5: + eofReached_ 标志: 允许部分索引落盘(未到 EOF 也能缓存, 下次秒开))

// 【作用】判定一个 Unicode 码点是否属于"标点"(在其后追加一个固定尾随空格的字符集合)。
//   用在 renderPage::renderLines 的"标点后留空格"逻辑里: 自然宽度渲染时, 仅在【标点符号之后】
//   追加一个固定空格(四分之一字形宽), 汉字之间永不加隙(用户 2026-10-28 拍板: 宽度上不要撑满、
//   文字之间不要加间隙、只在标点后加空格)。
// 【入参】cp —— UTF-8 解码出的 Unicode 码点(utf8NextCodepoint 返回值)。
// 【返回值】true = 是标点(其后追加尾随空格); false = 不是(汉字/字母/数字等, 永不加隙)。
//   覆盖范围(中文 TXT 实际会遇到的标点 + 兜底):
//     U+3000..U+303F  CJK 符号与标点(、。〈〉《》「」『』【】〔〕…〆 全角空格等)
//     U+2010..U+2027  通用标点(–—‘’“”…†‡等, 中文引号/破折号/省略号都在此段)
//     U+FF01..U+FF0F / U+FF1A..U+FF20 / U+FF3B..U+FF40 / U+FF5B..U+FF65
//                     全角标点(！＂＃：；〈＠［］｛～)+半角 CJK 标点(｡｢｣)，刻意排除全角字母数字
//     U+0021..U+002F / U+003A..U+0040 / U+005B..U+0060 / U+007B..U+007E  ASCII 标点
inline bool txtIsPunct(const uint32_t cp) {
  return (cp >= 0x3000 && cp <= 0x303F)     // CJK Symbols and Punctuation
         || (cp >= 0x2010 && cp <= 0x2027)  // General Punctuation(引号/破折号/省略号)
         || (cp >= 0xFF01 && cp <= 0xFF0F)  // 全角标点段 1(！＂＃…．／)
         || (cp >= 0xFF1A && cp <= 0xFF20)  // 全角标点段 2(：；〈＝〉＠)
         || (cp >= 0xFF3B && cp <= 0xFF40)  // 全角标点段 3(［＼］＾＿)
         || (cp >= 0xFF5B && cp <= 0xFF65)  // 全角标点段 4(｛｜｝～)+半角 CJK 标点(｡｢｣)
         || (cp >= 0x0021 && cp <= 0x002F)  // ASCII 标点段 1(!"#…/)
         || (cp >= 0x003A && cp <= 0x0040)  // ASCII 标点段 2(:;<=>?@)
         || (cp >= 0x005B && cp <= 0x0060)  // ASCII 标点段 3([\]^_`)
         || (cp >= 0x007B && cp <= 0x007E); // ASCII 标点段 4({|}~)
}

// [2026-11-28 专注阅读接入 TXT] ASCII 字母判定(词内字节级扫描用)。
//   专注阅读只对英文词生效(与 EPUB 引擎同口径: 标点/数字/CJK 不算词内字母)。
//   ASCII 字母恒单字节, 字节级判定安全; 带 音标的扩展拉丁字母(é 等)按词边界处理(可接受近似)。
inline bool txtIsAsciiLetter(const unsigned char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

// [2026-11-28 专注阅读接入 TXT] 行内是否含英文词(任一 ASCII 字母)。
//   用于 renderPage 的逐字路径门槛: 纯 CJK 行不开逐字绘制(无词可加粗, 保持原整行路径零开销)。
inline bool txtLineHasLatinWord(const char* s) {
  for (; *s != '\0'; ++s) {
    if (txtIsAsciiLetter(static_cast<unsigned char>(*s))) return true;
  }
  return false;
}

// 【作用】[2026-11-05 诊断·"书签页按下一页两页内容相同"取证] 计算一页正文的轻量指纹:
//   取前 3 个非空行(每行最多 64 字节)做 FNV-1a 32-bit 哈希。相邻两次 render 的 [FP] 日志
//   对拍即可判定"页号推进了但正文没换": fp 相同 = 内容错页(预载错配或索引重复页起点)。
//   相同页重复渲染 fp 稳定一致(纯函数, 无状态); 空页(无非空行)返回 FNV 偏移基值 0x811C9DC5。
// 【入参】lines —— 页正文行(currentPageLines / prefetchLines_ 均可);
//         outNonEmpty —— 可空出参, 回传统计到的非空行数(0=空页)。
// 【返回值】32-bit FNV-1a 指纹(仅用于日志对拍, 不参与任何业务逻辑)。
inline uint32_t txtPageFingerprint(const std::vector<std::string>& lines, int* outNonEmpty = nullptr) {
  uint32_t h = 2166136261u;             // FNV-1a 32-bit offset basis(0x811C9DC5)
  int nonEmpty = 0;
  for (const auto& l : lines) {
    if (l.empty()) continue;
    const size_t n = l.size() < 64 ? l.size() : 64;
    for (size_t i = 0; i < n; ++i) {
      h ^= static_cast<uint8_t>(l[i]);  // 作用: 逐字节异或后乘素数 —— FNV-1a 标准迭代
      h *= 16777619u;                   // FNV-1a 32-bit prime
    }
    if (++nonEmpty >= 3) break;         // 前 3 个非空行足以区分相邻页
  }
  if (outNonEmpty != nullptr) *outNonEmpty = nonEmpty;
  return h;
}

// 【作用】空格宽倍率(TXT 排版用)。
//   [2026-11-26 用户指令"文字设置里的布局的词间距不要了, 移除掉, 不要生效"] 词间距已从
//   文字设置面板删除 → 倍率恒 1.0×(空格宽不变)。函数保留(调用点按行内/换行两处算空格宽),
//   但不再读取任何设置项。
inline float txtWordScale() { return 1.0f; }

// 【作用】[2026-11-25 v5·版式补齐] 判断行首是否已有前导空白(ASCII 空格 / 全角空格 U+3000)。
//   用于段落缩进: 自带缩进的中文 TXT 段不再叠加缩进(避免双重缩进)。
inline bool txtHasLeadingWhitespace(const std::string& line) {
  if (line.empty()) return true;
  const unsigned char c0 = static_cast<unsigned char>(line[0]);
  if (c0 == ' ') return true;
  return line.size() >= 3 && c0 == 0xE3 && static_cast<unsigned char>(line[1]) == 0x80 &&
         static_cast<unsigned char>(line[2]) == 0x80;  // UTF-8 U+3000 全角空格
}

// 【作用】[2026-11-25 v5·版式补齐] 修正行宽 = 自然渲染宽 + 空格缩放差(词间距) + 字符间隙(字间距)。
//   断行测宽与 renderPage 对齐计算共用, 保证"测量口径 = 绘制口径"(不溢出、不留诡异大空)。
//   O(L) 单遍: 只需统计 UTF-8 字符数与 ASCII 空格数(逐字宽度修正由逐字路径处理)。
//   [2026-11-27] 加出参 outChars: 把统计到的 UTF-8 字符数带回给调用方(renderPage 的
//   JUSTIFIED 均摊要用"间隙数 = 字符数-1", 免得再数一遍)。
// 【入参】r/fontId —— 测量渲染器与字体; text —— UTF-8 行内容;
//         wordScale —— 空格宽倍率(txtWordScale()); letterSp —— 每字间距 px(SETTINGS.effLetterSpacingPx());
//         outChars —— 可选出参, 回传 UTF-8 字符数(含空格)。
inline int txtMeasuredLineWidth(GfxRenderer& r, const int fontId, const char* text, const float wordScale,
                                const int letterSp, int* outChars = nullptr) {
  int width = r.getTextAdvanceX(fontId, text, EpdFontFamily::REGULAR);
  if (wordScale == 1.0f && letterSp <= 0) return width;  // 默认档: 自然宽即最终宽(现状路径零开销)
  int nChars = 0;
  int nSpaces = 0;
  const char* p = text;
  while (*p) {
    const unsigned char c = static_cast<unsigned char>(*p);
    const size_t cl = (c < 0x80) ? 1 : (c < 0xE0) ? 2 : (c < 0xF0) ? 3 : 4;
    if (c == ' ') ++nSpaces;
    ++nChars;
    p += cl;
  }
  if (nSpaces > 0 && wordScale != 1.0f) {
    const int spaceBase = r.getTextAdvanceX(fontId, " ", EpdFontFamily::REGULAR);
    width += static_cast<int>((wordScale - 1.0f) * static_cast<float>(spaceBase) * nSpaces);
  }
  if (nChars > 1 && letterSp > 0) width += letterSp * (nChars - 1);
  if (outChars) *outChars = nChars;
  return width;
}

// 【作用】[2026-11-05 并发修复] buildIndexStreaming 全量重建期间置位 indexBuilding_ 的 RAII 守卫:
//   构造置 true / 析构置 false, 函数内任意 early return(首读失败/开文件失败)都会正确复位。
//   ensurePageBuilt 见该标志直接返回 —— 若只靠 indexMutex_ 排队, loopTask 按键路径会阻塞
//   整个重建时长(大书分钟级)→ 喂狗/冻结风险。
struct IndexBuildingFlag {
  std::atomic<bool>& f;
  explicit IndexBuildingFlag(std::atomic<bool>& flag) : f(flag) { f.store(true, std::memory_order_release); }
  ~IndexBuildingFlag() { f.store(false, std::memory_order_release); }
  IndexBuildingFlag(const IndexBuildingFlag&) = delete;
  IndexBuildingFlag& operator=(const IndexBuildingFlag&) = delete;
};
}  // namespace

void TxtReaderActivity::onEnter() {
  Activity::onEnter();

  // [2026-11-23 用户指令"深色只影响阅读页"+"做成记忆开关"] 深色(反色)状态限定在阅读会话内:
  //   进入阅读器按持久化开关 SETTINGS.readerDarkMode 应用(0=关默认/1=开, 菜单"深色"项切换并
  //   落盘), 退出阅读器 onExit 强制恢复白底 —— 主页/文件浏览器/设置等其它界面永不被反色。
  //   开关本身持久化(NVS), 下次打开图书按开关状态进入深色; 恢复出厂经 resetToDefaults 回关。
  display.setInverted(SETTINGS.readerDarkMode != 0);

  if (!txt) {
    return;
  }

  ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);

  // 【阅读时长 / 自动翻页】载入本书已存秒数、记录本次会话起点、同步菜单设置的自动翻页间隔与节流时间戳。
  readingSecondsTotal_ = loadReadingSeconds();
  sessionStartMs_ = millis();
  autoTurnOption_ = SETTINGS.readerAutoTurnOption;
  autoTurnLastMs_ = millis();

  txt->setupCacheDir();

  // [2026-11-26 本书样式] 进书读本书 bookstyle.bin sidecar → 置整套 RAM 覆盖(SETTINGS.bookStyle):
  //   与 EpubReaderActivity::onEnter 同构。生效值统一走 SETTINGS.eff*(排版/边距单一口径),
  //   本书参数与全局不同即自动重建排版缓存(下方缓存头写入/校验/哈希全部走 eff 值)。
  //   本书字体加载失败的降级链在 ensureLoaded 内(本书→全局→flash 内置, 绝不清全局设置)。
  {
    BookStylePref::Data data;
    if (BookStylePref::read(txt->getCachePath(), data)) {
      BookStylePref::applyToOverride(SETTINGS.bookStyle, data);
      SETTINGS.bookStyle.active = true;
      LOG_INF("TRS", "Book style override: font='%s' pt=%u ls=%u margin=%u", data.family, data.fontPointSize,
              data.lineSpacingPct, data.screenMargin);
    } else {
      // [2026-11-26 用户指令"书没有记录时要有默认配置"] 无 sidecar → 套用【固定默认配置】
      //   (不是照抄全局): 字体=简体中文 NotoSansSC(家族名按注册表解析), 字号 14pt, 行距 1.0,
      //   字间距 0, 额外段落间距=标准, 段落缩进 0, 对齐=截断, 屏幕边距 0, 样式全关。
      //   只落 RAM 不写 SD —— 用户真改了某项才写 bookstyle.bin。
      BookStylePref::applyToOverride(SETTINGS.bookStyle, BookStylePref::dataFromDefaults(&sdFontSystem.registry()));
      SETTINGS.bookStyle.active = true;
      LOG_INF("TRS", "Book style default: font='%s' pt=%u ls=%u margin=%u", SETTINGS.bookStyle.family,
              SETTINGS.bookStyle.fontPointSize, SETTINGS.bookStyle.lineSpacingPct,
              SETTINGS.bookStyle.screenMargin);
    }
    // TXT 不经 ReaderActivity 的 onEnter ensureLoaded(SD 字库靠 CJK miss 钩子惰性装载,
    // 当前全局字族已覆盖本书文本时永不触发), 覆盖生效后须显式换装一次本书字族。
    // 【持锁】ensureLoaded 会 delete/create 字体对象, 必须与渲染任务串行; ActivityManager
    //   调 onEnter 前【已释放】RenderLock(ActivityManager.cpp:214), 故这里自己取锁。
    {
      RenderLock lock;
      sdFontSystem.ensureLoaded(renderer);
    }

    // [2026-11-28 断句接入 TXT] TXT 文件没有语言元数据: 开启断句时默认挂英文 Liang 音节规则
    //   (Hyphenator 内部是全局静态的语言缓存; EPUB 打开时 Section 会按书的 dc:language 重设,
    //   两条阅读管线交替使用互不残留 —— EPUB 每次进书都会覆盖本值)。
    if (SETTINGS.effHyphenation() != 0) {
      Hyphenator::setPreferredLanguage("en");
    }
  }

  // [2026-10-27 撤回会话全程 baseless] 不再会话全程释放 _prevFb: 正常阅读保留 52KB 差分基准,
  //   走差分快刷(无白闪)。仅在跳转变索引未覆盖、构建遇低堆 OOM 时, 才在 requestJumpToPage /
  //   extendIndexToJumpTarget 中按需释放 _prevFb 腾堆, 构建成功后再尝试恢复基准。

  // Save current txt as last opened file and add to recent books
  auto filePath = txt->getPath();
  auto fileName = filePath.substr(filePath.rfind('/') + 1);
  APP_STATE.openEpubPath = filePath;
  APP_STATE.saveToFile();

  // 2026-08-13: 检索同目录封面图片作为「最近图书」封面路径。仅 BMP 能被当前封面渲染器
  // (BaseTheme/Lyra/Lyra3Covers/RoundedRaff 的 drawRecentBookCover, 内部用 Bitmap.parseHeaders
  // 要求 bfType==0x4D42) 直接渲染; PNG/JPG 会因 parse 失败而回退为「无封面」。无论格式如何都写入
  // coverBmpPath, 待后续扩展渲染管线以原生支持 PNG/JPG(见 findCoverImageInSameDir 注释)。
  const std::string coverPath = findCoverImageInSameDir(filePath);
  RECENT_BOOKS.addBook(filePath, fileName, "", coverPath);

  // Trigger first update
  requestUpdate();
}

void TxtReaderActivity::onExit() {
  // [2026-11-23 用户指令"深色只影响阅读页"] 退出阅读器恢复全局白底黑字(若本次会话内开过
  //   菜单"深色", facade 层反色只允许作用于阅读会话, 见 onEnter 注释)。
  display.setInverted(false);

  // [2026-11-26 本书样式] 覆盖是阅读会话局部状态, 退出即清: 之后本函数尾部及任何界面
  //   (CJK miss 钩子/needsHomeReload)触发的 ensureLoaded 都必须解析到【全局】字族字号,
  //   否则本书覆盖会泄漏给主页/文件浏览器。必须先于下方 releaseSdCardFontCaches 等
  //   字库回收路径(与 EpubReaderActivity::onExit 同序)。
  // [2026-11-26] 记住本次会话是否用了本书专属字体(清 bookStyle 之前取): 没用且当前实例
  //   正好是全局 14pt 时, 退出保留该实例给 home 复用(省一次 SD 读 + 一轮卸载/装载)。
  //   [2026-11-26 默认配置] 判据收紧为"本书字体与全局字体不同": 默认配置用的就是
  //   全局那套中文字体(家族名相同), 此时退出后可以保留 14pt 实例给 home 复用
  //   (省一次 SD 读 + 一轮卸载/装载); 只有本书真换了字体家族才必须卸载。
  const bool usedBookFont = (SETTINGS.bookStyle.active && SETTINGS.bookStyle.family[0] != '\0' &&
                              strcmp(SETTINGS.bookStyle.family, SETTINGS.sdFontFamilyName) != 0);
  SETTINGS.bookStyle = CrossPointSettings::BookStyleOverride{};

  // [2026-09-24] pages/totalPage 改为百分比上报(与 EPUB 同约定: pages=全书进度%[0,100], totalPage=100)。
  //   当前页 0 基, 已读=currentPage+1; 全书进度% = (currentPage+1)/totalPages*100, 四舍五入并钳到 [0,100]。
  const int txtProgressPercent = (totalPages > 0)
      ? static_cast<int>((currentPage + 1) * 100.0f / totalPages + 0.5f)
      : 0;
  const int txtPages = (txtProgressPercent < 0) ? 0 : (txtProgressPercent > 100 ? 100 : txtProgressPercent);

  // [2026-09-24] 书名/路径须在 txt.reset() 之前抓取(之后悬空); 供下方 setBookProgress 透传与重启续开路径使用。
  std::string bookTitle = txt ? txt->getTitle() : "";
  std::string exitPath  = txt ? txt->getPath()  : "";

  Activity::onExit();

  // [2026-10-12 全局方向] 不再强制恢复 Portrait: 退出阅读器后保持 SETTINGS.orientation
  //   (全局方向, 与 EpubReaderActivity::onExit 同构; 开机时 main.cpp setup 后已统一应用)。
  ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);

  // [2026-11-27 锚定进度落盘] 退出前补一次进度落盘: 锚定态 render 提前返回不走 saveProgress,
  //   且翻页只在其成功沿落盘 —— 用户"锚定期翻页后立即退出/菜单退出阅读"时, 此处兜底存住
  //   当前阅读位置(锚定中取链偏移, 正常态取当前页偏移; 守卫不满足时静默跳过, 无副作用)。
  saveProgress();
  // 【阅读时长】本会话时长累加后落盘(必须在 txt.reset() 之前, 否则取不到缓存目录)
  {
    const uint32_t sessionSec = (millis() - sessionStartMs_) / 1000;
    saveReadingSeconds(readingSecondsTotal_ + sessionSec);
  }
  // 【阅读菜单设置持久化】深色 / 自动翻页 / 行距段距 经手动 toJson/fromJson 存 NVS, 退出时一并落盘
  // [2026-10-27 退出崩溃修复] saveToFile 内部 toJson→getSettingsList→std::function 装箱走
  //   libstdc++ 的 operator new, 堆耗尽时其内部抛 std::bad_alloc(-fno-exceptions 只管本仓库
  //   代码, 预编译库内部的 throw 拦不住)→ std::terminate → abort → 重启(addr2line 实证:
  //   onExit→saveToFile→SettingsList.h:132 new, free=7.6KB 时刻)。本项目 -fno-exceptions
  //   无法 try/catch, 改用【堆闸】: free<16KB 时跳过本次保存(仅 UI 偏好, 丢失无害,
  //   下次正常退出补存), 退出路径永不崩机。
  if (ESP.getFreeHeap() >= 16u * 1024u) {
    SETTINGS.saveToFile();
  } else {
    LOG_ERR("TRS", "skip settings save on exit: free=%u too low", (unsigned)ESP.getFreeHeap());
  }

  // [2026-09-18] 退出时落盘已建索引(含部分构建): 下次打开若进度页落在已建范围内即秒开,
  //   不再每次从头重建。eofReached_ 标志已随缓存写入, 部分索引也能正确恢复为"未到 EOF"续建态。
  //   [2026-10-27 流式落盘] 驻留流式态(pageOffsets 恒空)改为 flush 增量缓冲 + 回写头部, 索引本体在 SD。
  {  // [2026-11-05 并发修复] 退出时索引落盘/复位段持锁: render 可能还差一帧在预取, 防读到半清空态
    std::lock_guard<std::recursive_mutex> lk(indexMutex_);
    if (indexOnSd_) {
      flushIndexAppend();  // 追加缓冲落盘 + 头部 numPages/eof 回写(失败最多丢 ≤256 页, 下次续建)
    } else if (!pageOffsets.empty()) {
      savePageIndexCache();  // 已建索引落盘(无论是否到 EOF), 供下次秒开
    }
    pageOffsets.clear();
    // [2026-10-26 驻留] 退出时复位驻留态(索引本体在 SD 完好, 无需任何落盘动作; 防状态残留到复用场景)。
    indexOnSd_ = false;
    indexOffsetsStart_ = 0;
    sdIndexPages_ = 0;          // [2026-10-27 流式落盘] 流式状态一并复位
    sdAppendBuf_.clear();
    indexNumPagesPos_ = 0;
    lastIndexOffset_ = 0;
  }
  prefetchValid_ = false;    // [翻页预取 2026-10-21] 退出时清预载态
  prefetchForPage_ = -1;
  prefetchLines_.clear();    //   并释放预载行占用的堆内存
  currentPageLines.clear();
  rebuildPending_ = false;   // [2026-09-18] 退出时清协作态, 避免残留标志影响下次进入
  jumpTargetPage_ = -1;
  rebuildAnchorOffset_ = 0;
  APP_STATE.readerActivityLoadCount = 0;
  APP_STATE.saveToFile();
  txt.reset();

  // 退出阅读器时释放 SD 字体渲染缓存（字形位图/advance 表），
  // 使 free/largest 回弹到接近打开前水平，不常驻内存。
  // [2026-11-03 Fix A] 传 true = 强制收割墓碑延迟释放环(deferredFreeFontBlock 推入的 24KB glyph
  //   mini-arena + ~5KB advance 表): 退出时渲染任务已被 RenderLock 挡在锁外(ActivityManager::exitActivity
  //   先持锁再调 onExit), 无并发渲染读字体数组 → 零 UAF 窗口; 否则墓碑环须等 kFontTombGraceMs=2000
  //   宽限 + 下一次字体操作才真回收, 退出后落内置 UI 界面不碰 SD 字体 → 29KB 一直挂在环里不归还,
  //   实测 largest 卡在 ~8KB(free 虽回到 ~32KB 但碎片不合并)。强制收割后 largest 回弹到接近进书前水平。
  renderer.releaseSdCardFontCaches(true);  // [2026-11-03 Fix A] 退出强制收割墓碑, 消除 largest 卡 ~8KB 浮亏

  // [2026-11-11 空闲全卸载] 用户指令: 退出阅读器后不保留任何 SD 字体驻留(字形缓存/advance
  //   表/区间表/kern 类表/.cpfont 句柄全释放), largest 回弹到进书前水平。unloadForIdle 内部
  //   先落盘 advance 表再卸载 + 强制收割墓碑; 无 SD 字族时 no-op(保住 flash fallback)。
  //   重载: 进书 ensureLoaded / 界面动态中文 CJK miss 钩子; 固定中文 UI 文案走 flash 字体,
  //   下方"正在保存状态"/"正在跳转" toast 不受影响。此处置于上报分支之前 → 下方 TLS 握手
  //   多得 ~15-20KB 堆, 且 :273 ensurePrevFrameBuffer 重建 52KB 差分基准的成功率因 largest
  //   变大而提高(退出静默重启的碎片抽签更少中)。RenderLock 仍持有(exitActivity 调 onExit)。
  sdFontSystem.unloadForIdle(renderer, /*keepUiInstanceIfSame=*/!usedBookFont);

  // [2026-09-24] 参考 EPUB/PDF 做法: 退出时若需要上报(setBookProgress 周期内首次 + 云端书), 此刻堆仍被阅读会话占满,
  //   TLS 握手会 OOM(日志实证: free 跌到 3KB、esp_wifi_init 报 ESP_ERR_NO_MEM)。故释放内存 + 释放 _prevFb 差分基准后
  //   阻塞上报, 再静默重启; 重启后由 type=7(文件浏览器来源)或 type=8(最近阅读来源)路由(main.cpp)回 TXT 的"上一级"界面
  //   (文件浏览器定位到本书所在目录, 或最近阅读列表), 而非重开 TXT 本身(用户 09-24 纠正: 与 EPUB/PDF 同行为)。
  if (ReadProgressReporter::shouldReportReadingProgress(txtPages, 100)) {
    // 软重启全程 ~2s 且屏幕保留旧画面, 先明示"正在保存状态"避免用户以为按键无响应/死机。
    GUI.drawPopup(renderer, tr(STR_SAVING_STATUS));  // 自行刷屏, 叠加"正在保存状态"提示框
    delay(500);                                // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s), 保证 toast 真实上屏

    // 作用: display.releasePrevFrameBuffer() —— 释放 ~52KB 差分基准帧缓冲(幂等, 内部 _prevFb 为 null 时直接返回)。
    //   上方已释放阅读会话内存, 但 _prevFb 仍占 ~52KB 连续 DRAM, 是 wolfSSL 握手 OOM 的根因; 释放后
    //   free/largest 回弹, 握手不易 OOM。时序安全: toast 已物理上屏且此后不再刷新屏幕, 释放不影响已显示内容。
    display.releasePrevFrameBuffer();           // 释放 52KB, 给上报腾堆

    ReadProgressReporter::stopAndReportReadingProgressBlocking(txtPages, 100, bookTitle);  // 阻塞等结果(成功/失败均返回)

    // 重启后回 TXT 的"上一级"界面(type=7=文件浏览器定位到本书目录 / type=8=最近阅读列表 / type=9=主页, 与 EPUB/PDF 同机制);
    //   三态由 goToReader 注入的来源标记决定: 从最近阅读打开→type=8 回最近阅读; 从文件浏览器打开→type=7 回文件浏览器;
    //   其它入口(Home 继续阅读挂件 / PhonePush / Web / KOReader)→type=9 回主页(而非错误地跳 sdcard)。
    //   [2026-10-23] 映射集中到 ActivityManager::readerReopenType(): 选择器来源→10, 列表来源→8, 文件浏览器→7, 其它→9。
    //   clearReopen 由 main.cpp 路由消费时执行, 此处只写。
    const uint8_t reopenType = activityManager.readerReopenType();
    NvsStore::instance().setReopenFile(reopenType, exitPath);
    // [2026-10-20] 软重启前弹"正在跳转"toast...(与 VRCode 范式一致)。
    GUI.drawPopup(renderer, tr(STR_JUMPING));
    delay(1200);  // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏可见
    // [2026-11-02] 重启前真·黑刷已集中到 silentRestart() 内的 blackFlashBeforeRestart(), 此处删除避免双黑闪。

    silentRestart();                           // 软重启(整理堆碎片) → 重启后路由按 reopenType(7/8/9) 回 TXT 的上一级界面
    return;                                    // ESP.restart() 为硬复位, 此处仅防御性收尾
  }

  // [2026-10-08] 已撤销"前向跳页 _prevFb 不可恢复 → 退出静默重启"分支: 远跳不再释放 _prevFb(见 requestJumpToPage),
  //   故不会进入不可恢复态; 此分支删除。上报路径(上方)的静默重启保留(为给 wolfSSL 握手腾 52KB 堆)。

  // [2026-09-24] 周期内非首次(或特征码无效)也需推进 NVS 计数, 否则 5 周期永远卡在 skip 态,
  //   后续阅读再也不会触发上报; 仅推进计数、不连网(详见 ReadProgressReporter::consumeReadSlotIfActive)。
  ReadProgressReporter::consumeReadSlotIfActive();

  // [2026-10-26 Msg7·借帧重开] 开书借出态的"整会话白闪"已通过 initializeReader 构建后立即静默重启重开本书
  //   (命中完整缓存不再借帧)根除; 此处仅保留【退出期兜底】: 若退出时堆碎片导致 52KB 差分基准无法恢复
  //   (largest<52KB —— 即 ensurePrevFrameBuffer 返回 false), 与其让下一个界面走 baseless 降级全刷(每帧白闪、
  //   无差分), 不如回收 _prevFb 后静默重启整理堆碎片 —— 重启后堆全新、_prevFb 自然重建为全白,
  //   由 reopen type(7/8/9, readerOrigin 映射)路由回 TXT 的上一级界面(文件浏览器/最近阅读/主页)。
  //   正常会话(阅读内存已释放、堆已恢复)ensure 成功 → 预约一次白刷全清, 保证下一界面差分开局干净无残影, 不重启。
  //   [2026-10-27 回退] "退出一律静默重启"试点实测退出偏慢, 已按用户指令回退: 恢复"ensure 成功 →
  //   会话内返回"; 开书失败的低堆场景改在 initializeReader 侧做"失败 → 静默重启重开本书"。
  // [2026-10-27 撤回会话全程 baseless] 退出时清 baseless 标志并恢复 52KB 差分基准: 若会话内曾因跳转低堆
  //   按需释放过 _prevFb, 此处确保下一界面拿到干净差分基准(字体缓存已释放, 堆足够); 拿不回(largest<52KB)
  //   则回收后静默重启兜底(下方)。
  display.setBaselessMode(false);  // 仅清标志, 不重建
  if (!display.ensurePrevFrameBuffer()) {
    LOG_ERR("TRS", "TxtReader onExit: failed to recover _prevFb (low memory) -> silent restart");
    display.releasePrevFrameBuffer();   // 回收 52KB 差分基准(幂等, 已为 null 时直接返回)
    GUI.drawPopup(renderer, tr(STR_JUMPING));  // 自行刷屏, 明示"正在跳转"
    delay(1200);                      // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏
    const uint8_t reopenType = activityManager.readerReopenType();
    NvsStore::instance().setReopenFile(reopenType, exitPath);
    // [2026-11-02] 重启前真·黑刷已集中到 silentRestart() 内的 blackFlashBeforeRestart(), 此处删除避免双黑闪。

    silentRestart();                  // 软重启(整理堆碎片) → 重启后路由按 reopenType(7/8/9) 回 TXT 的上一级界面
    return;                           // ESP.restart() 为硬复位, 防御性收尾
  }
  display.forceFullClearNext();  // 退出时堆已恢复: GC 黑刷全清, 保证下一界面差分开局干净无残影([2026-11-06 白刷→黑刷], 与 EPUB onExit/VRCode 退出同策略)
  LOG_DBG("TRS", "TxtReader onExit: _prevFb recovered, forceFullClearNext armed");

  // 无需上报: 正常退出。上方内存已释放, ActivityManager 切走时由 clearToBlack 负责过渡黑屏。
}

// 【作用】在 filePath 同目录下检索封面图片, 命中即返回其绝对路径; 整目录无图片则返回 ""。
//         检索优先级: ① 与本书同名(去扩展名)的图片; ② 以 "cover" 开头的图片;
//         ③ 任意 .bmp; ④ 任意图片(.png/.jpg/.jpeg/.gif)。
//         注意: 当前「最近图书」封面渲染器(BaseTheme/Lyra/Lyra3Covers/RoundedRaff 的 drawRecentBookCover)
//         仅支持 BMP —— Bitmap::parseHeaders() 要求 bfType==0x4D42, PNG/JPG 会 parse 失败并回退为「无封面」。
//         因此本函数无论找到哪种图片都写进 coverBmpPath: BMP 立即可用, 非 BMP 待后续扩展渲染管线。
// 【入参】filePath — 当前打开的 txt 绝对路径。
// 【返回值】std::string — 封面图片的绝对路径, 或 ""(同目录无图片)。
std::string TxtReaderActivity::findCoverImageInSameDir(const std::string& filePath) const {
  const size_t slash = filePath.rfind('/');
  // 目录: 保留末尾 '/', 方便后面 dir + 文件名 拼出绝对路径。
  const std::string dir = (slash == std::string::npos) ? std::string("/") : filePath.substr(0, slash + 1);
  const std::string base = (slash == std::string::npos) ? filePath : filePath.substr(slash + 1);
  const size_t dot = base.rfind('.');
  const std::string stem = (dot != std::string::npos && dot > 0) ? base.substr(0, dot) : base;

  const auto files = Storage.listFiles(dir.c_str(), 200);
  std::string sameName;  // 与本书同名(去扩展名)的图片
  std::string coverImg;  // 以 "cover" 开头的图片
  std::string anyBmp;    // 任意 .bmp
  std::string anyImg;    // 任意图片(兜底)

  for (const auto& f : files) {
    std::string name = f.c_str();  // listFiles 可能返回带目录前缀, 统一剥到纯文件名
    const size_t fs = name.rfind('/');
    if (fs != std::string::npos) name = name.substr(fs + 1);
    if (name.empty()) continue;
    if (name.back() == '/') continue;  // 跳过子目录条目
    // 仅接受图片扩展名。
    const bool isImg = FsHelpers::hasBmpExtension(name) || FsHelpers::hasPngExtension(name) ||
                       FsHelpers::hasJpgExtension(name) || FsHelpers::hasGifExtension(name);
    if (!isImg) continue;

    if (anyImg.empty()) anyImg = name;
    if (anyBmp.empty() && FsHelpers::hasBmpExtension(name)) anyBmp = name;
    if (coverImg.empty() && name.rfind("cover", 0) == 0) coverImg = name;
    if (sameName.empty() && !stem.empty()) {
      const size_t nd = name.rfind('.');
      const std::string nstem = (nd != std::string::npos) ? name.substr(0, nd) : name;
      if (nstem == stem) sameName = name;
    }
  }

  // 优先级: 同名 > cover > 任意 bmp > 任意图片。
  const std::string chosen =
      !sameName.empty() ? sameName : (!coverImg.empty() ? coverImg : (!anyBmp.empty() ? anyBmp : anyImg));
  if (chosen.empty()) return "";
  return dir + chosen;
}

void TxtReaderActivity::loop() {
  // ═══ [2026-11-27 响应性修复] 消费"阻塞期锁存"的按键沿 ═══
  //  背景: 排一整页/建一页索引要 ~1.3s 且跑在主循环任务里 → 期间 gpio.update() 不采样 →
  //  InputManager 只在"两次采样的电平差"上产生沿 → 阻塞窗口内"按下又松开"的短按整段
  //  丢失(用户: 按键按很多遍才响应一次; 真机 log: [LOOP] New max loop duration: 1359 ms
  //  (activity: 1355 ms))。排版期已改为每隔几十字符补采样一次并把沿【锁存】
  //  (见 sampleInputDuringLayout), 这里统一取走消费。
  //  读完即清: 本帧之后阻塞期新采到的沿留给下一帧(不会重复触发)。
  const bool latchedPrev = latchedPageTurnPrev();
  const bool latchedNext = latchedPageTurnNext();
  const bool latchedConfirmRel = mappedInput.latchedWasReleased(MappedInputManager::Button::Confirm);
  const bool latchedBackRel = mappedInput.latchedWasReleased(MappedInputManager::Button::Back);
  const bool latchedAny = mappedInput.latchedWasAnyPressed();
  mappedInput.clearLatchedEdges();
  // 记录最近一次用户输入时刻: 后台补建每轮要排一整页, 用户刚按过键就跳过本轮补建,
  //   让 loop 保持 ~10ms 一轮(见 extendIndexToAnchor/extendIndexToJumpTarget 顶部)。
  if (latchedAny || mappedInput.wasAnyPressed() || mappedInput.wasAnyReleased()) {
    lastUserInputMs_ = millis();
  }
  // 锚定期进度落盘: 渲染任务消化待翻页后 anchorReadIdx_ 变了 → 由 loop 任务补一次
  //   saveProgress(渲染任务不写 SD, 避免与 loop 任务抢 SD; 链偏移精确, 页号为粗值)。
  //   落盘失败(拿不到锁, 渲染任务正在排版)→ 不推进水位, 下一帧再试。
  if (anchorReading_ && anchorReadIdx_ != lastProgressAnchorIdx_) {
    if (saveProgress()) {
      lastProgressAnchorIdx_ = anchorReadIdx_;
    }
  }
  // [2026-11-13 e39p1_touch] 横滑翻页: 必须在 handleBackNavigation 之前判定 ——
  //   左缘起手的"从左往右滑"同时满足 wasBackGesture(返回手势), 若先走返回导航会把
  //   翻页手势吞成退出; 本帧有横滑翻页时跳过返回导航(翻页优先, 退出仍可靠物理 Back 键)。
  const auto swipeTurn = ReaderUtils::detectSwipePageTurn(mappedInput);
  if (!swipeTurn.prev && !swipeTurn.next &&
      ReaderUtils::handleBackNavigation(mappedInput, activityManager, txt ? txt->getPath().c_str() : "",
                                        {this, [](void* ctx) { static_cast<TxtReaderActivity*>(ctx)->onGoHome(); }},
                                        latchedBackRel)) {
    return;
  }

  // [2026-09-14 WDT 修复·方案A] 懒重建进行中: 按时间预算增量扩展索引到保留位置(anchor),
  //   每次主循环迭代只花 ~20ms, 返回后 Arduino 外层循环喂 Task WDT —— 不再阻塞分钟级导致
  //   task_wdt abort(菜单改方向/行距的旧路径即如此)。期间翻页/菜单输入暂停(索引未覆盖目标页,
  //   正文不可渲染), Back 退出仍可用(上方已处理); 构建完成即 requestUpdate 恢复正文显示。
  if (rebuildPending_) {
    // [2026-11-27 锚定阅读·方案A] 锚定态: 后台索引补建期间放行阅读输入 —— 翻页走锚点链
    //   (anchorTurn 自延伸, 不依赖索引覆盖), 确认键/长按书签/提示框均镜像正常路径(见下)。
    // [2026-11-27 修复·锚定期确认键失灵] 锚定态的后台补建是从 0 页建到锚点(大书分钟级,
    //   实测《三国演义》p0→p2555 约 3 分半), 旧版此分支只放行翻页 → 确认键(开菜单)整段
    //   无响应, 用户以为设备坏了(真机 log: 143s~152s 连续 15+ 次 Confirm PRESS 零反应)。
    //   修复 = 输入处理镜像正常路径: 短按确认 → 开阅读菜单 / 长按 → 加书签 / toast 关闭
    //   / 翻页(锚点链)。菜单回传的跳页(GO_TO/书签)经 requestJumpToPage 出口统一退出锚定;
    //   菜单改布局经 rebuildIndex 重进锚定(捕获链当前位置, 粗页号不可用)。
    if (anchorReading_) {
      const auto touch = ReaderUtils::detectTouchPageTurn(renderer, mappedInput);
      auto [aPrev, aNext, aTilt] = ReaderUtils::detectPageTurn(mappedInput);
      aPrev = aPrev || touch.prev || swipeTurn.prev;
      aNext = aNext || touch.next || swipeTurn.next;
      // [2026-11-27 响应性修复] 并入"阻塞期锁存"的翻页沿: 后台补建期间(每轮排一整页
      //   ~1.3s)用户按的键在电平上不留痕 → 锁存里捞回来, 一次短按也不丢。
      aPrev = aPrev || latchedPrev;
      aNext = aNext || latchedNext;
      const bool tapAsConfirm = mappedInput.wasTapAsConfirm();
      // 临时提示(加书签等): 期间吞掉其它输入, 确认键/点按或 2 秒到点自动消失(语义同正常路径)
      if (toastUntilMs_ != 0) {
        if (ignoreNextConfirmRelease_ &&
            (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || tapAsConfirm)) {
          ignoreNextConfirmRelease_ = false;  // 菜单确认动作的尾巴, 先吞掉不关提示
          return;
        }
        if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || tapAsConfirm ||
            latchedConfirmRel || millis() >= toastUntilMs_) {
          toastUntilMs_ = 0;
          toastMsg_.clear();
          ignoreNextConfirmRelease_ = false;
          requestUpdate();
          return;
        }
        return;  // 提示期间吞翻页(同正常路径)
      }
      // 长按(>=BOOKMARK_HOLD_MS) → 加/移书签(语义同正常路径; addBookmark 锚定态取链偏移为定位键)
      const bool bookmarkKeyHeld =
          mappedInput.isPressed(MappedInputManager::Button::Confirm)
#if defined(LONGCLICK) && LONGCLICK
          || mappedInput.isPressed(MappedInputManager::Button::Up)
          || mappedInput.isPressed(MappedInputManager::Button::Down)
#endif
          ;
      if (bookmarkKeyHeld) {
        if (mappedInput.getHeldTime() >= ReaderUtils::BOOKMARK_HOLD_MS && !bookmarkLongPressHandled_) {
          LOG_INF("TRS", "[ANCHOR] Long-press bookmark key: held %lums -> addBookmark()",
                  (unsigned long)mappedInput.getHeldTime());
          addBookmark();
          bookmarkLongPressHandled_ = true;
          if (mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
            ignoreNextConfirmRelease_ = true;
          }
#if defined(LONGCLICK) && LONGCLICK
          ignoreNextUpDownRelease_ = true;  // 松手不误翻页(下方翻页检测前消费该释放沿)
#endif
          requestUpdate();
        }
        return;  // 长按期间不响应翻页
      } else {
        bookmarkLongPressHandled_ = false;
      }
      // 短按确认键/正文点按 → 打开阅读菜单(本次修复的核心: 锚定期菜单可用)
      // [2026-11-27 响应性修复] latchedConfirmRel: 补建阻塞窗口内按下的确认键(松开沿
      //   同样在电平上不留痕)→ 锁存里捞回来, 否则"按确认键开菜单"要按很多遍。
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || tapAsConfirm || latchedConfirmRel) {
        if (ignoreNextConfirmRelease_) {
          ignoreNextConfirmRelease_ = false;
        } else {
          LOG_INF("TRS", "[ANCHOR] Confirm -> openReaderMenu (background build continues)");
          openReaderMenu();
        }
        return;
      }
      // 长按加书签后的松手沿不翻页(与正常路径 LONGCLICK 分支同款)
#if defined(LONGCLICK) && LONGCLICK
      if (ignoreNextUpDownRelease_) {
        ignoreNextUpDownRelease_ = false;
        aPrev = false;
        aNext = false;
      }
#endif
      if (aPrev && !aNext) {
        anchorTurn(false);
        return;
      }
      if (aNext && !aPrev) {
        anchorTurn(true);
        return;
      }
      // 自动翻页: 锚定期间照常计时翻页(链尾延伸失败/到 EOF 时 anchorTurn 原地停住, 不刷屏)
      if (autoTurnOption_ > 0) {
        const uint32_t intervalMs = autoTurnIntervalMs();
        if (intervalMs > 0 && millis() - autoTurnLastMs_ >= intervalMs) {
          autoTurnLastMs_ = millis();
          anchorTurn(true);
          return;
        }
      }
    }
    // 分帧协作: 远跳(jumpTargetPage_>=0)走 extendIndexToJumpTarget 按页索引扩展; 否则(菜单改方向/行距)
    // 走 extendIndexToAnchor 按保留偏移扩展。两者都是预算式, 每次返回即喂 TWDT, 不再阻塞 loopTask。
    if (jumpTargetPage_ >= 0) extendIndexToJumpTarget(jumpTargetPage_);
    else extendIndexToAnchor();
    return;
  }

  // [2026-10-27 v9 skip-frame 自动重渲染] render 任务跳帧(pageOffsetAt 失败)后在此补渲染同一页。
  //   loop() 跑在主任务, render 跑在 render 任务 —— 与 auto-turn 同款跨任务约定: 只置
  //   requestUpdate 标志/发 notify, 不直接碰渲染状态(见 L271 注释的跨任务铁律)。
  //   计数在触发时递增, 达 8 次(≈4s, 覆盖实测 3~4s 的 SD 故障窗口)后放弃等按键;
  //   渲染成功帧会清零计数(见 render() 页起点读取成功分支)。
  if (pageOffsetRetryPending_) {
    if (pageOffsetRetryCount_ >= 8) {
      pageOffsetRetryPending_ = false;  // 放弃: SD 故障窗口超时, 等用户下一次按键
    } else if (millis() >= pageOffsetRetryAtMs_) {
      pageOffsetRetryCount_++;
      pageOffsetRetryPending_ = false;
      LOG_DBG("TRS", "auto re-render p%d after skip (attempt %u/8)", currentPage, pageOffsetRetryCount_);
      requestUpdate();
      return;
    }
  }

  // [2026-10-26 回退] 曾在此处加 loop() 空闲期 extendIndexBackground 以提速后台索引 —— **已撤回**。
  //   根因: render()/render 尾部跑在 render 任务(core1, ActivityManager::renderTaskLoop), loop() 跑在
  //   主任务(core0); 两任务并发调用同一个非线程安全的索引构建器 + SdCardFont 内部状态 → 主任务
  //   buildAdvanceTable/onGlyphMiss 改写字体 overflow/advance 缓存的同时, render 任务 PrewarmScope ctor
  //   → clearCache → clearOverflow 对同一批指针 delete[] → "free() target pointer is outside heap areas"
  //   断言崩溃(设备 log 已 addr2line 钉死, elf ff765c772)。索引补全只允许留在 render 任务内
  //   (render 尾部 + rebuildPending_ 分支), 任何跨任务调用必须先过 RenderLock 级别的串行化。

  const auto touch = ReaderUtils::detectTouchPageTurn(renderer, mappedInput);
  auto [prevTriggered, nextTriggered, fromTilt] = ReaderUtils::detectPageTurn(mappedInput);
  // [2026-11-13 e39p1_touch] 横滑翻页并入: 从左往右滑=prev / 从右往左滑=next(见 loop 顶部注释)
  prevTriggered = prevTriggered || touch.prev || swipeTurn.prev;
  nextTriggered = nextTriggered || touch.next || swipeTurn.next;
  // [2026-11-27 响应性修复] 并入"阻塞期锁存"的翻页沿(建索引/排版阻塞窗口内的短按)。
  prevTriggered = prevTriggered || latchedPrev;
  nextTriggered = nextTriggered || latchedNext;
  // [2026-08-19] 长按自动连翻: 按住方向键超延迟后每间隔自动翻一页(仅长按行为=关时启用, 与跳章/转屏互斥)
  {
    static ReaderUtils::AutoRepeatState s_autoRepeat;
    auto repeat = ReaderUtils::detectAutoRepeatPageTurn(mappedInput, s_autoRepeat);
    prevTriggered = prevTriggered || repeat.prev;
    nextTriggered = nextTriggered || repeat.next;
  }
  // [2026-11-14 e39p1_touch] 正文点按 = 确认键: 短按弹阅读菜单、提示框期间关提示。
  // 作用: wasTapAsConfirm(false) —— 本帧一次干净屏幕点击折算成 Button::Confirm 短按;
  //       阅读器正文不画底部提示条(用户 2026-11-14 拍板), 故全屏可点、无需排除提示带。
  //       横滑翻页(>=60px)/拖动(>28px)/超长按(>2s)已被 wasTouchTap 否决, 不冲突。
  const bool tapAsConfirm = mappedInput.wasTapAsConfirm();
  // 临时提示(toast): 期间吞掉其它输入, 任意键或 2 秒后自动消失并重绘页面
  if (toastUntilMs_ != 0) {
    // [2026-10-26 修复] ignoreNextConfirmRelease_ 置位时, 弹框显示后的第一次 Confirm 释放是"菜单确认
    //   动作的尾巴"(GO_TO/书签守卫、长按书签等路径设置), 必须先吞掉而不能拿来关弹框 —— 否则用户松开
    //   确认键的瞬间弹框即被关掉(e-ink 刷新 ~400ms 根本来不及画出), 表现为"GO_TO 完全没效果"。
    //   吞掉后弹框继续显示, 由下一次按键释放或 2s 超时关闭。
    if (ignoreNextConfirmRelease_ &&
        (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || tapAsConfirm)) {
      ignoreNextConfirmRelease_ = false;
      return;
    }
    // [2026-11-13 e39p1_touch] 横滑翻页帧不吞: 同一次 swipe 会被 wasBackGesture() 合成
    // Back 释放沿, 若此处先消费就变成"关 toast"而不是翻页(翻页优先)。
    if ((!swipeTurn.prev && !swipeTurn.next &&
         (mappedInput.wasReleased(MappedInputManager::Button::Back) || latchedBackRel ||
          mappedInput.wasReleased(MappedInputManager::Button::Confirm) || latchedConfirmRel || tapAsConfirm)) ||
        millis() >= toastUntilMs_) {
      toastUntilMs_ = 0;
      toastMsg_.clear();
      // 清提示时一并解除"抑制菜单", 避免之后短按确认键打不开菜单
      ignoreNextConfirmRelease_ = false;
      requestUpdate();
      return;
    }
    return;
  }

  // [2026-10-26 v8 防闪退] 排版期(render 任务/core1 或本任务)检出垃圾文本区(解码跳过率
  //   ≥60% 的行, 坏文件特征) → 弹一次提示告知用户转换编码或换书; 垃圾区行已在
  //   layoutPageFromBuffer 清空降级, 不再进渲染(字形 miss 风暴 = 跨核 UAF 引爆器, 已拆除)。
  //   仅提示一次, 不刷屏。
  if (textDecodeFailed_ && !textDecodeToastShown_) {
    textDecodeToastShown_ = true;
    showToast(tr(STR_TEXT_DECODE_FAILED), /*indexStyle=*/true);
    return;
  }

  // 短按确认键 → 打开 TXT 阅读菜单(截图同款); 长按已触发的书签动作会把随后释放吞掉, 避免误开菜单。
  // [2026-11-14 e39p1_touch] 正文点按(tapAsConfirm)与短按确认键等价, 同样弹 menu。
  // [2026-11-27 响应性修复] latchedConfirmRel: 阻塞窗口内按下的确认键(松开沿在电平上不留痕)。
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || tapAsConfirm || latchedConfirmRel) {
    if (ignoreNextConfirmRelease_) {
      ignoreNextConfirmRelease_ = false;
    } else {
      openReaderMenu();
    }
    return;  // 菜单已开或释放已吞掉, 本帧不再处理翻页
  }

  // 长按(>=BOOKMARK_HOLD_MS) → 把当前页加入/移出书签。
  //   - 确认键: 始终支持(本阅读器默认行为)。
  //   - 上/下键: 仅当构建时定义了 -DLONGCLICK=1 才复用此手势(与确认键一致),
  //     用于"短按上/下翻页、长按下/上键加书签"的二合一布局。
  // 长按期间不响应翻页(上/下键的短按翻页改由松手结算, 见下方 #if LONGCLICK 分支),
  // 避免长按过程中误翻页或连翻。
  const bool bookmarkKeyHeld =
      mappedInput.isPressed(MappedInputManager::Button::Confirm)
#if defined(LONGCLICK) && LONGCLICK
      || mappedInput.isPressed(MappedInputManager::Button::Up)
      || mappedInput.isPressed(MappedInputManager::Button::Down)
#endif
      ;
  if (bookmarkKeyHeld) {
    if (mappedInput.getHeldTime() >= ReaderUtils::BOOKMARK_HOLD_MS && !bookmarkLongPressHandled_) {
      // 【诊断日志】确认已识别为长按(合成键或真实键按住时长达标), 即将调用 addBookmark()
      LOG_INF("TRS", "Long-press bookmark key: held %lums >= %ums -> addBookmark()",
              (unsigned long)mappedInput.getHeldTime(), (unsigned long)ReaderUtils::BOOKMARK_HOLD_MS);
      addBookmark();
      bookmarkLongPressHandled_ = true;   // 本次长按只触发一次
      if (mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
        ignoreNextConfirmRelease_ = true;   // 确认键: 松开不误开菜单
      }
#if defined(LONGCLICK) && LONGCLICK
      ignoreNextUpDownRelease_ = true;      // 上/下键: 松开不误翻页
#endif
      requestUpdate();
    }
    return;  // 长按期间不响应翻页
  } else {
    // 所有书签键均已松开 → 解除长按标志, 允许下次再触发
    bookmarkLongPressHandled_ = false;
  }

#if defined(LONGCLICK) && LONGCLICK
  // LONGCLICK 构建: 上/下键短按(松手)翻页, 长按(>=BOOKMARK_HOLD_MS)已在上方面块处理为加/移书签。
  // 按住期间 detectPageTurn 对上/下键的贡献已在上方被 return 拦截, 此处仅接管"松手"翻页,
  // 既保留短按翻页手感, 又避免长按过程中翻页。
  if (!mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
      !mappedInput.isPressed(MappedInputManager::Button::Up) &&
      !mappedInput.isPressed(MappedInputManager::Button::Down)) {
    if (ignoreNextUpDownRelease_) {
      // 刚结束一次长按(已加书签), 本次松手不翻页
      ignoreNextUpDownRelease_ = false;
    } else if (mappedInput.wasReleased(MappedInputManager::Button::Up)) {
      if (currentPage > 0) {
        // [2026-11-05 诊断·两页相同取证] 翻页键现场: 记录页号推进 —— 若后续 render 的 displayedPage
        //   与此处的目标页不符, 说明页号在 render 前被并发改动(竞态)。
        const int turnFrom = currentPage;
        currentPage--;
        LOG_INF("TRS", "[TURN] prev(Up rel) p%d -> p%d", turnFrom, currentPage);
        requestUpdate();
        autoTurnLastMs_ = millis();  // 上一页 + 手动翻页重置自动翻页计时(Q10)
      }
      return;
    } else if (mappedInput.wasReleased(MappedInputManager::Button::Down)) {
      // [2026-11-27 响应性修复] allowInputSampling=true: 主循环任务排版期补采样按键
      ensurePageBuilt(currentPage + 1, /*allowInputSampling=*/true);  // 确保下一页已构建(到 EOF 则 totalPages 同步更新)
      if (!eofReached_ || currentPage < totalPages - 1) {
        // [2026-11-05 诊断·两页相同取证] 翻页键现场: 记录页号推进(同上)。
        const int turnFrom = currentPage;
        currentPage++;
        LOG_INF("TRS", "[TURN] next(Down rel) p%d -> p%d", turnFrom, currentPage);
        requestUpdate(); autoTurnLastMs_ = millis();   // 下一页 + 手动翻页重置自动翻页计时(Q10)
      } else {
        // [2026-11-13 用户指令] 已是末页: 弹 toast"已经是最后一页"(原为直接 onGoHome 回主页)
        showToast(tr(STR_ALREADY_LAST_PAGE));
      }
      return;
    }
  }
#endif

  // 自动翻页: 达到设定间隔则自动翻一页(菜单打开时本 loop 不运行, 不与菜单抢输入)。
  if (autoTurnOption_ > 0) {
    const uint32_t intervalMs = autoTurnIntervalMs();
    if (intervalMs > 0 && millis() - autoTurnLastMs_ >= intervalMs) {
      autoTurnLastMs_ = millis();
      if (!eofReached_ || currentPage < totalPages - 1) {
        ensurePageBuilt(currentPage + 1, /*allowInputSampling=*/true);
        if (!eofReached_ || currentPage < totalPages - 1) {
          const int turnFrom = currentPage;  // [2026-11-05 诊断·两页相同取证] 自动翻页页号推进
          currentPage++;
          LOG_INF("TRS", "[TURN] next(auto) p%d -> p%d", turnFrom, currentPage);
          requestUpdate();
          return;
        }
      }
    }
  }

  if (!prevTriggered && !nextTriggered) {
    return;
  }

  if (prevTriggered && currentPage > 0) {
    const int turnFrom = currentPage;  // [2026-11-05 诊断·两页相同取证] 翻页键现场: 记录页号推进
    currentPage--;
    LOG_INF("TRS", "[TURN] prev p%d -> p%d", turnFrom, currentPage);
    requestUpdate();
    autoTurnLastMs_ = millis();   // 手动上一页 → 重置自动翻页计时(Q10)
  } else if (nextTriggered) {
    // [2026-11-27 响应性修复] allowInputSampling=true: 主循环任务排版期补采样按键
    ensurePageBuilt(currentPage + 1, /*allowInputSampling=*/true);  // 确保下一页已构建(到 EOF 则 totalPages 同步更新)
    if (!eofReached_ || currentPage < totalPages - 1) {
      const int turnFrom = currentPage;  // [2026-11-05 诊断·两页相同取证] 翻页键现场: 记录页号推进
      currentPage++;
      LOG_INF("TRS", "[TURN] next p%d -> p%d", turnFrom, currentPage);
      requestUpdate();
      autoTurnLastMs_ = millis();   // 手动下一页 → 重置自动翻页计时(Q10)
    } else {
      // [2026-11-13 用户指令] 已是末页: 弹 toast"已经是最后一页"(原为直接 onGoHome 回主页)
      showToast(tr(STR_ALREADY_LAST_PAGE));
    }
  }
}

void TxtReaderActivity::initializeReader() {
  if (initialized) {
    return;
  }

  // [2026-10-26 优化·去白闪] 入口【不再】释放 _prevFb: 保留 _prevFb 让"Indexing"弹窗走差分刷新(不白闪),
  //   弹窗上屏后才在 buildPageIndex 内释放 52KB 借给索引构建(见 buildPageIndex 注释), 既给构建留足堆余量,
  //   又消除入口白闪。构建后若 _prevFb 能重建(堆有 52KB 连续块, pageOffsets 改 vector 后更易)→ 差分快刷
  //   继续阅读; 重建失败 → 落盘索引 + 静默重启重开本书(Msg7 设计, 用户拍板恢复, 见下方 else 分支)。
  recomputeLayout();

  //   命中缓存且【已覆盖恢复页】(eofReached_ 完整索引, 或部分索引页数 > 进度页) → 直接复用, 秒开, 不重建;
  //   无缓存 / 部分缓存未覆盖恢复页 → lazy-first: 无缓存才建第 0 页起, 已有部分缓存则从末页续建,
  //   剩余索引仅【按需】构建 —— 正向翻页由 loop() 的 ensurePageBuilt(currentPage+1) 续建下一页,
  //   远页恢复/跳页由 render 的 isPageIndexReady -> requestJumpToPage 分帧协作态(已有 Indexing 弹窗)
  //   建到目标页; _prevFb 不首开释放, 读书全程差分快刷。(2026-10-27 修复详见下方 cacheUsable 注释)
  const bool indexCacheLoaded = loadPageIndexCache();
  // [2026-10-27 lazy-first] 提前载入存档阅读位置: 懒建落地页需要 currentPage 已知才能
  //   ensurePageBuilt(currentPage) 只建到落地页; 旧逻辑 loadProgress() 在文件末尾(:586)调用,
  //   彼时全量索引已建好无需 currentPage。此处前移对 fullCache 分支同样安全(仅 eofReached_ 时钳制)。
  loadProgress();
  // [2026-10-27 修复·部分缓存被弃用死循环] 旧判定 fullCache = (indexCacheLoaded && eofReached_) 只认
  //   "建到 EOF 的完整缓存" —— 大书永远只建到跳转目标页(eof=0), 部分缓存【每次进书】都走 else 分支被
  //   pageOffsets.clear() 扔掉: render 发现 !isPageIndexReady(进度页) → requestJumpToPage 释放 _prevFb
  //   重建到进度页(516 页 < 刚扔掉的 522 页!) → 每次进书都"重新建索引" + 白刷 + 缓存越用越少
  //   (10-27 log 三连实证: 缓存 522/517 页 > 进度 515 却仍 "jump build to p515")。
  //   修复: 命中判定扩展为 "eofReached_ 或 缓存已覆盖恢复页(builtIndexPages() > currentPage)" ——
  //   覆盖即沿用(零重建零白刷直接开读); 未覆盖时保留部分缓存、render 协作态从缓存末页续建到恢复页
  //   (比从第 0 页重建快 N 页); 仅【无缓存】才初始化为第 0 页。
  //   [2026-10-27 流式落盘] 页数统一走 builtIndexPages(): 驻留模式(现含部分索引驻留)下 pageOffsets
  //   恒空, 页数来自 sdIndexPages_(已落盘)+sdAppendBuf_(缓冲), 判定语义不变。
  const bool cacheUsable =
      indexCacheLoaded &&
      (eofReached_ || builtIndexPages() > currentPage);
  if (cacheUsable) {
    // 缓存命中(完整索引, 或部分索引已覆盖恢复页): 沿用已加载缓存, 不重建。
    //   完整缓存: loadPageIndexCache 已设 totalPages(精确) + eofReached_=true;
    //   部分缓存: eofReached_=false, totalPages 稍后由估算值兜底(见下方 !eofReached_ 分支)。
    //   同时清零 TXT 构建重启预算(本次重开成功, 预算只统计连续失败, 见 main.cpp txtBuildRestart*)。
    txtBuildRestartBudgetReset();
    // [2026-10-26 内存体检·紧配副作用修复] 紧配加载保留了 _prevFb(52KB), 叠加大索引(7649 页 =
    //   30.6KB)后堆见底 —— 实测 largest=7.9KB/free=20KB: SD 读失败(read -1 → reopen+piecewise
    //   retry 刷屏)、renderPage 的 PrewarmScope reserve OOM → abort 闪退(addr2line 实证)。
    //   52KB 基准 + 30KB 索引 + 系统 ~187KB 在 296KB 堆上【不可兼得】, 堆见底时释放基准换运行
    //   安全: 释放 + 保持 baseless(displayBuffer 在 baseless 下不会自动重建 _prevFb, 防"释放→
    //   重建→又见底"振荡) + 白刷一次 → 本会话降级 baseless 白刷(稳定, 与借帧重建同款体验)。
    //   中小书索引极小, 体检必过, 照常全程差分。
    // [2026-10-27 撤回会话全程 baseless] 正常阅读保留 _prevFb 差分快刷: 仅开书缓存载入后堆见底
    //   (largest<12KB, 大索引叠加 52KB 基准不可兼得)才释放基准换稳定运行(白刷一次降级)。
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 12u * 1024u) {
      LOG_ERR("TRS", "TxtReader initializeReader: heap drained after cache load (largest<12KB) -> release _prevFb for stable baseless session");
      display.releasePrevFrameBuffer();
      display.setBaselessMode(true);
      renderer.forceFullClearNext();  // [2026-11-06 白刷→黑刷] 降级全刷改 GC 黑闪(原白闪)
    } else {
      // 重新拿回 _prevFb 以恢复差分刷新(开书首帧全刷, 无回归); 拿不回则开书白刷一次降级, 不崩。
      display.setBaselessMode(false); // 仅清标志, 不重建
      if (!display.ensurePrevFrameBuffer()) {
        renderer.forceFullClearNext();  // [2026-11-06 白刷→黑刷] 开书降级全刷改 GC 黑闪(原白闪)
        LOG_DBG("TRS", "TxtReader initializeReader: cache hit but _prevFb not re-acquired, black-flash open fallback");
      }
    }
  } else {
    // 无缓存, 或部分缓存尚未覆盖恢复页:
    if (!indexCacheLoaded) {
      std::lock_guard<std::recursive_mutex> lk(indexMutex_);  // [2026-11-05 并发修复] 清表+复位与并发构建路径串行化
      eofReached_ = false;
      pageOffsets.clear();
      pageOffsets.push_back(0);  // 第 0 页起点 = 偏移 0
    } else {
      // [2026-10-27 修复·部分缓存被弃用死循环] 缓存已加载但页数不足恢复页: 【保留】已加载偏移表,
      //   render 的 isPageIndexReady->requestJumpToPage 协作态会从 pageOffsets.back()(缓存末页)续建
      //   到恢复页 —— 比从第 0 页重建快 N 页。旧实现无条件 clear()+push_back(0) 把部分缓存整个扔掉。
      eofReached_ = false;
    }
    // [2026-10-27 lazy-first] 取消首开同步全量构建(buildPageIndex->buildIndexStreaming): 仅建落地页偏移,
    //   远页恢复交给 render 的 isPageIndexReady->requestJumpToPage 分帧协作态(已有 Indexing 弹窗, :1390)。
    //   [2026-10-27 撤回后台索引] 删除 render 尾 extendIndexBackground() 的 15ms 全量后台续建: 索引仅按需构建
    //   (正向翻页续建下一页 + 跳页协作建到目标页), 不再后台抢建整本。
    //   _prevFb 不首开释放 -> 读书全程差分快刷; 首开不再以 eofReached_ 判失败(懒建下本就 false)
    //   -> 删除 Msg7 静默重启逻辑(开书失败改在跳转/续建路径按需释放+重启兜底)。
    constexpr int kLazyBootstrapPages = 30;  // 落地页近首页时同步建(毫秒级, 无弹窗); 远页交给 render 协作态
    if (currentPage > 0 && currentPage <= kLazyBootstrapPages) {
      ensurePageBuilt(currentPage, /*allowInputSampling=*/true);  // 落地页就绪即 render 开读; 失败概率极低, 由后台续建兜底
    }
    // 不再调用 buildPageIndex(), 不再 setBaselessMode/ensurePrevFrameBuffer/silentRestart;
    // display 维持 onEnter 设定的模式(普通会话差分快刷, baseless 会话保持 baseless)。
  }

  // [2026-09-19 修复] 估算总页数必须【无条件】计算(仅作未到 EOF 时的回退显示):
  //   命中"部分缓存"(indexCacheLoaded=true 但 eofReached_=false)时上方分支会重建, 此处仍可兜底;
  //   但重建成功后 eofReached_=true, 下方 if 不覆盖, totalPages 保持精确值。
  estimatedTotalPages_ = estimateTotalPages();
  // 未到 EOF(无缓存 / 部分缓存 / 本次建索引失败)时状态栏显示 "当前页/~估算总页";
  //   命中【完整】缓存或本次建索引成功(eofReached_=true)时 loadPageIndexCache 已把
  //   totalPages 设为精确页数, 此处不覆盖。
  if (!eofReached_) {
    // [2026-10-30 上探跟随] 部分缓存/无缓存: 总页数取 max(估算, 已建), 已建页数超过估算时显示上浮值。
    const int built = builtIndexPages();
    totalPages = built > estimatedTotalPages_ ? built : estimatedTotalPages_;
  }

  // 作用: 换书/重新初始化时清掉上一次的编码判定, 否则新文件会沿用旧文件的
  //       编码(例如从 GBK 中文书切到 Shift-JIS 日文书时整本变成乱码)。
  encodingDetected_ = false;
  sourceEncoding_ = encoding::Type::Unknown;

  // [2026-10-27 lazy-first] 存档阅读位置 currentPage 已在上方 initializeReader 开头 loadProgress()
  //   前移载入; 落地页懒建 + render 尾部后台续建已覆盖"保留进度、不回首页"需求, 此处不再调用。

  initialized = true;
}


// 【作用】[2026-10-27 扩容防爆] 构建路径的 vector 扩容安全闸(详见 .h 声明): 确保容量 ≥ targetPage+1。
//         背景: pageOffsets 从 520 页建到 5999 页必经倍增 1040→2080→4160→8320, 8320 项扩容瞬时峰值
//         = 旧块 16.6KB + 新块 33.3KB ≈ 50KB, 实测 largest 仅 30.9KB → new 失败 abort(ELF c9335cb24)。
// 【入参】targetPage — 本次构建要覆盖到的目标页(0-based)。
// 【返回值】bool — true=容量就绪; false=堆不够, 调用方必须降级(严禁继续 push_back)。
bool TxtReaderActivity::ensureIndexCapacity(int targetPage) {
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);  // [2026-11-05 并发修复] pageOffsets.capacity/reserve 需串行化
  if (targetPage < 0) return true;  // 防御
  const size_t needItems = static_cast<size_t>(targetPage) + 1u;
  if (needItems <= pageOffsets.capacity()) return true;  // 容量本就足够, 零扩容
  // 作用: heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) — 最大连续可分配块(碎片堆的真实约束)。
  const size_t needBytes = needItems * sizeof(uint32_t);
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  // 4KB 余量: 覆盖构建期间的临时分配(tempLines/chunkBuf 等约 8KB 级已在堆上复用, 此处只挡"扩容本身必炸")
  if (largest < needBytes + 4u * 1024u) {
    LOG_ERR("TRS", "ensureIndexCapacity: need %uB for p%d but largest=%uB -> capacity gate BLOCKED",
            (unsigned)needBytes, targetPage, (unsigned)largest);
    return false;
  }
  // 作用: vector::reserve(n) — 一次性分配 n 项连续内存, 此后 push_back 不再触发倍增扩容。
  //       闸门已过(largest ≥ need+4KB), reserve 不会失败, 无 abort 风险。
  pageOffsets.reserve(needItems);
  LOG_INF("TRS", "ensureIndexCapacity: reserved %u items (%uB) up to p%d (largest was %uB)",
          (unsigned)needItems, (unsigned)needBytes, targetPage, (unsigned)largest);
  return true;
}

// =====================================================================
// [2026-10-27 索引流式落盘·边写边传] RAM/SD 双形态索引的统一构建抽象
// =====================================================================

int TxtReaderActivity::builtIndexPages() const {
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);  // [2026-11-05 并发修复] 与另一任务的 ensurePageBuilt 串行化
  // 【作用】统一"索引已建页数": RAM 态读 pageOffsets.size(); 驻留流式态读 sdIndexPages_(已落盘)
  //         + sdAppendBuf_.size()(待 flush)。构建循环/覆盖判断/进度弹窗的页数来源, 替代裸读
  //         pageOffsets.size()(驻留态 RAM 表恒空, 裸读恒 0 会把进度弹窗/覆盖判断全部打歪)。
  // 【入参】无。 【返回值】int — 已构建总页数(含未 flush 缓冲页)。
  return indexOnSd_ ? sdIndexPages_ + static_cast<int>(sdAppendBuf_.size())
                    : static_cast<int>(pageOffsets.size());
}

size_t TxtReaderActivity::lastIndexOffset() const {
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);  // [2026-11-05 并发修复] 与另一任务的 ensurePageBuilt 串行化
  // 【作用】取最后一条已建页起点(构建循环下一页的排版起点): RAM 态=pageOffsets.back();
  //         驻留流式态=lastIndexOffset_ 内存镜像(indexAppend 时同步维护, 免每次 4B SD 回读)。
  // 【入参】无。 【返回值】size_t — 最后一条页起点偏移(空索引返回 0)。
  if (!indexOnSd_) return pageOffsets.empty() ? 0 : pageOffsets.back();
  return lastIndexOffset_;
}

void TxtReaderActivity::indexAppend(size_t offset) {
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);  // [2026-11-05 并发修复] 与另一任务的 ensurePageBuilt 串行化
  // [2026-11-05 并发修复·防倒灌守卫] 新页起点必须严格大于末条, 否则拒收:
  //   并发双扩索引的历史形态是两个线程各追加一条"同值下一页起点"(实测 p35=p36=9665), 即使将来某处
  //   漏了锁, 这里也能把第二条同值/倒退记录拦下, 保证索引单调性(页起点必须随页号严格递增)。
  //   正常路径不可能触发: 三个构建循环(ensurePageBuilt/extendIndexToJumpTarget/extendIndexToAnchor)
  //   都在 append 前有 `nextOffset <= offset → 视为 EOF/break` 推进检查。
  if (!indexOnSd_) {
    if (!pageOffsets.empty() && offset <= pageOffsets.back()) {
      LOG_ERR("TRS", "indexAppend: reject non-advancing offset %zu (RAM last=%zu)",
              offset, pageOffsets.back());
      return;
    }
  } else if (offset <= lastIndexOffset_) {
    LOG_ERR("TRS", "indexAppend: reject non-advancing offset %zu (SD last=%zu)", offset, lastIndexOffset_);
    return;
  }
  // 【作用】追加一条新页起点(构建循环统一入口, 取代 push_back): RAM 态零变化;
  //         驻留流式态进 1KB 增量缓冲, 满 kSdAppendFlushPages(256 页)批量 flush 写 SD ——
  //         RAM 占用与总页数无关, 几万页的书也能一路建下去(用户指令"边写边传")。
  // 【入参】offset — 新建页起点文件偏移(调用方已保证 > 前一条, 有推进)。
  // 【返回值】无。
  if (!indexOnSd_) {
    pageOffsets.push_back(offset);  // RAM 中小书: 行为与旧实现逐字节一致
    return;
  }
  lastIndexOffset_ = offset;  // 内存镜像: 构建循环的下一页排版起点, 免 SD 回读
  sdAppendBuf_.push_back(static_cast<uint32_t>(offset));
  if (sdAppendBuf_.size() >= kSdAppendFlushPages) {
    flushIndexAppend();  // 满 256 页批量落盘; 失败静默(缓冲保留, 下次 flush 重试)
  }
}

bool TxtReaderActivity::flushIndexAppend() {
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);  // [2026-11-05 并发修复] 自带保护(调用方均在持锁上下文, 递归锁安全)
  // 【作用】把增量缓冲批量追加写进 index.bin 并回写头部 numPages/eof。
  //         写入顺序 = 先追加偏移记录 → 再回写头部数字: 崩溃安全(头部页数只会 ≤ 盘上实际记录数,
  //         下次开书按头部读回, 丢的只是未 flush 的 ≤256 页, 从断点续建, 绝无撕裂索引)。
  // 【入参】无。
  // 【返回值】bool — true=成功(缓冲清空, sdIndexPages_ 前进); false=SD 失败(缓冲保留待重试)。
  //   注: 缓冲为空时仍回写头部(numPages/eof) —— 覆盖"eof 在本轮判定但零新页"的边角(续建起点恰在
  //   文件尾): 否则盘上 eof 恒 0, 每次开书都要空转一轮重新判定 EOF。
  if (!indexOnSd_) return true;  // RAM 态: 幂等成功
  const size_t firstPage = static_cast<size_t>(sdIndexPages_);
  const bool bufEmpty = sdAppendBuf_.empty();
  // 作用: Storage.open(path, oflag) —— 以 SdFat oflag 打开文件返回 HalFile; O_RDWR|O_CREAT
  //       【不截断】已有内容, 支持 seek+原位覆盖写(openFileForWrite 会截断整文件, 不能用于追加)。
  HalFile f = Storage.open((txt->getCachePath() + "/index.bin").c_str(), O_RDWR | O_CREAT);
  if (!f.isOpen()) {
    LOG_ERR("TRS", "flushIndexAppend: open index.bin failed (have %zu pages pending)",
            sdAppendBuf_.size());
    return false;
  }
  // ① 顺序追加偏移记录: 从偏移表起始 + 已落盘页数处继续写(定长 4B LE, 与 index.bin 格式一致)
  if (!bufEmpty && !f.seekSet(indexOffsetsStart_ + firstPage * sizeof(uint32_t))) {
    LOG_ERR("TRS", "flushIndexAppend: seek to offset-table tail failed");
    return false;
  }
  if (!bufEmpty) {
    for (uint32_t v : sdAppendBuf_) {
      serialization::writePod(f, v);  // 作用: writePod(Print&, T) — 按 4 字节小端写一个 pod
    }
  }
  // ② 回写头部: numPages(总页数)与 eof 标志在头部连续存放(位置已在 loadPageIndexCache /
  //    convertIndexToSdResident 记录于 indexNumPagesPos_), 一次 seek 后连写两笔
  if (!f.seekSet(indexNumPagesPos_)) {
    LOG_ERR("TRS", "flushIndexAppend: seek to header numPages failed");
    return false;
  }
  serialization::writePod(f, static_cast<uint32_t>(firstPage + sdAppendBuf_.size()));
  serialization::writePod(f, static_cast<uint8_t>(eofReached_ ? 1 : 0));
  // 作用: f.close() — 关闭文件并落盘 FAT 目录项; 不显式 close 时析构也会关, 此处显式以便立刻检查
  f.close();
  sdIndexPages_ += static_cast<int>(sdAppendBuf_.size());
  sdAppendBuf_.clear();
  LOG_DBG("TRS", "flushIndexAppend: index.bin now %d pages on SD (eof=%d)", sdIndexPages_, (int)eofReached_);
  return true;
}

bool TxtReaderActivity::convertIndexToSdResident() {
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);  // [2026-11-05 并发修复] RAM→SD 形态切换非原子, 必须串行化
  // 【作用】RAM 索引 → SD 流式驻留的一次性转换(容量闸门不过时调用, 用户指令"边写边传"的入口):
  //         ① 把 pageOffsets 现有内容全量落盘 index.bin(头+偏移表), 记录头部 numPages 字段位置与
  //            偏移表起始位置; ② 置驻留流式态; ③ pageOffsets 清空释放 RAM —— 此后构建走
  //            indexAppend 边写边传, RAM 恒 ~1KB 缓冲, 任意页数的书都能建完。
  // 【入参】无。
  // 【返回值】bool — true=转换成功(indexOnSd_=true); false=SD 写失败(调用方走静默重启降级, RAM 原样保留)。
  if (indexOnSd_) return true;               // 已在驻留态: 幂等成功
  if (pageOffsets.empty()) return false;     // 无可落盘内容(理论不可达: 索引至少含第 0 页)
  std::string cachePath = txt->getCachePath() + "/index.bin";
  HalFile f;
  // 作用: Storage.openFileForWrite(tag, path, f) — 以截断模式打开写句柄(全量重写, 头+表一次成型)
  if (!Storage.openFileForWrite("TRS", cachePath, f)) {
    LOG_ERR("TRS", "convertIndexToSdResident: open index.bin for write failed");
    return false;
  }
  // 写头部(字段顺序与 savePageIndexCache 逐字节一致, 保证 loadPageIndexCache 能读回)
  serialization::writePod(f, CACHE_MAGIC);
  serialization::writePod(f, CACHE_VERSION);
  serialization::writePod(f, static_cast<uint32_t>(txt->getFileSize()));
  serialization::writePod(f, static_cast<int32_t>(viewportWidth));
  serialization::writePod(f, static_cast<int32_t>(linesPerPage));
  serialization::writePod(f, static_cast<int32_t>(cachedFontId));
  serialization::writePod(f, static_cast<int32_t>(cachedScreenMargin));
  serialization::writePod(f, cachedParagraphAlignment);
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effLineSpacingPct()));
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effExtraParagraphSpacing()));
  // [2026-11-25 v8] 词间距/字间距/段落缩进(三者都改变断行点, 必须进头校验)。
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effWordSpacingPct()));
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effLetterSpacingPx()));
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effParaIndentChars()));
  indexNumPagesPos_ = f.position();  // 记录 numPages 字段位置(后续 flush 回写头部用, 不硬编码 28)
  serialization::writePod(f, static_cast<uint32_t>(pageOffsets.size()));
  serialization::writePod(f, static_cast<uint8_t>(eofReached_ ? 1 : 0));
  indexOffsetsStart_ = f.position();  // 记录偏移表起始位置(pageOffsetAt 按页号直读用)
  for (size_t offset : pageOffsets) {
    serialization::writePod(f, static_cast<uint32_t>(offset));
  }
  f.close();
  // 切换驻留流式态: RAM 偏移表整块释放(shrink_to_fit 归还 capacity, 真正把内存还回去)
  indexOnSd_ = true;
  sdIndexPages_ = static_cast<int>(pageOffsets.size());
  lastIndexOffset_ = pageOffsets.back();
  sdAppendBuf_.clear();
  pageOffsets.clear();
  pageOffsets.shrink_to_fit();
  LOG_INF("TRS", "convertIndexToSdResident: %d pages moved to SD streaming (RAM index freed, largest now %uB)",
          sdIndexPages_, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  return true;
}

void TxtReaderActivity::ensurePageBuilt(int targetPage, bool allowInputSampling) {
  // [2026-11-05 并发修复·真根因] 本函数历史上会被两个任务【并发】执行: loopTask 按键翻页预建
  //   currentPage+1 与 render 任务尾部预取 doPrefetchNextPage。二者同时进入扩索引 while 循环时
  //   都从 lastIndexOffset() 读到同一起点、各 append 一条"下一页起点" → 重复页起点(实测
  //   p35=p36=9665、p41=p42=11162, 页号变内容不变)+裸 push_back 数据竞争(UB)。
  //   修复 = 双保险: ①indexBuilding_ 快速路径 —— 全量重建(buildIndexStreaming)期间直接放弃,
  //   不排队(排队会让 loopTask 阻塞分钟级); ②indexMutex_ 串行化 —— 本函数与全部索引读写入口
  //   (builtIndexPages/lastIndexOffset/indexAppend/...)共用一把递归锁, 扩索引全过程独占。
  if (indexBuilding_.load(std::memory_order_acquire)) return;  // 全量重建进行中: 重建完成后由协作态兜底
  // [2026-11-27 响应性修复] 等锁期间补采样按键: 渲染任务可能正持锁排版(锚定页渲染 /
  //   翻页预取建索引 ~1.3s), 主循环干等 → 期间 gpio.update() 不采样 → 短按整段丢失。
  auto lk = lockIndex(allowInputSampling);                     // [2026-11-05 并发修复] 扩索引全程持锁
  if (eofReached_) return;                                   // 已到 EOF, 全部页已算好
  if (builtIndexPages() > targetPage) return;  // 已覆盖目标页, 无需再建(RAM/SD 流式两形态统一)
  // [2026-10-27 扩容防爆] 正向续建同样会让 pageOffsets 跨倍增边界(翻页到数千页时), 扩容失败 = abort。
  //   [2026-10-27 流式落盘] 堆不够扩容 → 不再放弃, 转 SD 流式驻留(边写边传)继续建;
  //   仅 SD 写也失败才不建(pageOffsetAt miss → skip-frame 重试兜底, 卡页但绝不崩)。
  if (!indexOnSd_ && !ensureIndexCapacity(targetPage)) {
    if (!convertIndexToSdResident()) return;
  }
  LOG_DBG("TRS", "ensurePageBuilt: extending index to >= page %d (have %d, sd=%d)", targetPage,
          builtIndexPages(), (int)indexOnSd_);
  // 从最后一页起点继续向后排版, 直到覆盖 targetPage 或到文件末尾。复用 loadPageAtOffset 的逐页布局逻辑。
  while (!eofReached_ && builtIndexPages() <= targetPage) {
    const size_t offset = lastIndexOffset();
    const size_t fileSize = txt->getFileSize();
    if (offset >= fileSize) { eofReached_ = true; break; }
    std::vector<std::string> tempLines;
    size_t nextOffset = offset;
    // 此时 offset < fileSize(line787 已判真 EOF 并 break), loadPageAtOffset 返回 false
    //   只可能是 SD 读取瞬态失败, 绝非文件末尾。误判为 EOF 会把本书截断并落盘 eof=1
    //   (下次开书直接少后半本)。改为不置 eofReached_, 退出构建循环, 等下次翻页 ensurePageBuilt 重试本页。
    if (!loadPageAtOffset(offset, tempLines, nextOffset, allowInputSampling)) { break; }
    if (nextOffset <= offset) { eofReached_ = true; break; }  // 无进展, 防死循环
    indexAppend(nextOffset);
    if (builtIndexPages() % 20 == 0) {
      vTaskDelay(1);          // 周期性让出, 保持系统响应
      // [修复 2026-09-18] 未订阅时跳过 reset, 避免 "task not found" 噪声
      resetTaskWatchdogIfSubscribed();  // [2026-09-18 修正] 改用项目封装: 仅当前任务已订阅 TWDT 才喂(本函数在 render 任务内为静默 no-op); loopTask 阻塞等待由 requestUpdateAndWait 喂狗兜底
      // [2026-10-24 UAF 取证] 堆完整性哨兵(仅记日志不中止): 本函数可能跑在 render 任务, loopTask 可能
      //   并发分配/释放堆, check_integrity_all 不持堆锁, 中止动作会有假阳性误伤风险, 故只记录证据。
      if (!heap_caps_check_integrity_all(true)) {
        LOG_ERR("TRS", "HEAP CORRUPTION during ensurePageBuilt at page %d (offset=%zu)",
                builtIndexPages(), offset);
      }
    }
  }
  const int builtPages = builtIndexPages();
  if (eofReached_) {
    // 仅完整构建(到 EOF)后才用精确页数覆盖估算值, 并落盘缓存供下次秒开。
    //   [2026-10-27 流式落盘] 驻留态下 savePageIndexCache 内部转 flushIndexAppend:
    //   追加缓冲记录 + 回写头部 numPages/eof=1(先记录后头部, 崩溃安全)。
    if (builtPages != totalPages) totalPages = builtPages;
    savePageIndexCache();
  } else {
    // [2026-10-30 上探跟随] 未到 EOF 但已构建页数已超估算值(如从 84 翻到 85/86...),
    //   显示总页数须随已建页数上浮, 不再卡死在估算值; 取 max(估算, 已建) 防止回退。
    const int shown = builtPages > estimatedTotalPages_ ? builtPages : estimatedTotalPages_;
    if (shown != totalPages) totalPages = shown;
  }
  // 构建期间保持估算值(estimatedTotalPages_), 状态栏显示 "当前页/~估算总页", 不被部分页数覆盖。
  LOG_DBG("TRS", "ensurePageBuilt: now %d pages (eof=%d, sd=%d)", builtIndexPages(), (int)eofReached_, (int)indexOnSd_);
}

int TxtReaderActivity::estimateTotalPages() {
  const size_t fileSize = txt->getFileSize();
  if (fileSize == 0) return 1;
  // 用样本串测平均字符宽度(像素): 取 20 个等宽近似字符, 避免为估算而排版整本。
  constexpr int kSampleN = 20;
  const char* sample = "abcdefghijklmnopqrst";  // 20 chars
  const int sampleW = renderer.getTextAdvanceX(cachedFontId, sample, EpdFontFamily::REGULAR);
  const float avgCharW = (sampleW > 0) ? static_cast<float>(sampleW) / kSampleN : 1.0f;
  const int charsPerLine = std::max(1, static_cast<int>(viewportWidth / avgCharW));
  // 每页字节 ≈ 每行字符数 × 行数(英文≈1字节/字符; 中文/UTF-8 多字节会使该估值偏小→页数偏多, 后续精确索引会修正)。
  const int bytesPerPage = std::max(1, charsPerLine * linesPerPage);
  const int est = static_cast<int>(fileSize / bytesPerPage) + 1;
  return est < 1 ? 1 : est;
}

// [2026-11-27 索引界面可退出] 提示条点击合成判据: 整页"正在索引"界面(rebuildPending_ 且非锚定)
//   画了"退出"提示条 → 放行点击(main.cpp 每帧据此开 setHintBarTapsEnabled), 用户点"退出"
//   合成 Back, 由 loop() 顶部的 handleBackNavigation 处理 —— 中断索引返回上一级, 不再"卡着不让点"。
//   正文态/锚定态维持基类默认(= isReaderActivity() → 抑制), 防误触正文底边, 与 2026-11-14 门控一致。
bool TxtReaderActivity::suppressesHintBarTaps() const {
  return !(rebuildPending_ && !anchorReading_);
}

// [2026-11-27 v2 书页快照·2026-11-27 内存回归修复] 采集"正在建那页"开头几行(见 .h 注释)。
//   ★与旧版的根本区别: 旧版 sampleIndexPreview() 会【再做一次整页排版】(loadPageAtOffset
//     → layoutPageFromBuffer), 每行一次 line/decoded/lineMap 堆分配 + 测量期字形 arena 重建,
//     相当于在堆最紧的建索期又插一脚 —— 2026-11-27 真机 largest 被压到 3.9KB(< 字形闸门 4KB)
//     → 全屏豆腐。现改为【直接用 builder 手里已有的 tempLines】: 零额外排版、零额外分配。
//   安全性: ①调用点在 builder 循环内(与 builder 同任务、同持 indexMutex_, 复用 chunkBuf_
//     零竞争); ②render 任务读 indexPreviewLines_ 与本写入经 indexMutex_ 串行化;
//     ③堆闸门: largest < kIndexPreviewMinLargest 时不采样(宁可少一块预览, 也不能拖垮出字)。
//   常驻: indexPreviewLines_ 前 5 行 ~1KB(原地替换, 容量保留, 无堆碎片)。
void TxtReaderActivity::captureIndexPreview(const std::vector<std::string>& pageLines) {
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);
  // ★原地 assign 复用已有 string 缓冲: 每建一页都调用本函数, 若用 clear()+push_back()
  //   会把 5 个短串的缓冲反复 free/new(建索期每秒几十页 → 持续堆抖动)。assign() 只在
  //   首次分配, 之后零分配, 常驻容量也不变。
  if (pageLines.empty() ||
      heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < kIndexPreviewMinLargest) {
    // 堆闸门: 连续块不足时不采样(预览是装饰功能, 出字才是功能)。
    indexPreviewLines_.clear();
    return;
  }
  size_t n = 0;
  for (const auto& l : pageLines) {
    if (n >= kIndexPreviewMaxLines) break;
    if (l.empty()) continue;  // 段间空行不进预览, 版面更紧凑
    if (n < indexPreviewLines_.size()) {
      indexPreviewLines_[n].assign(l);
    } else {
      indexPreviewLines_.push_back(l);
    }
    n++;
  }
  indexPreviewLines_.resize(n);  // 丢掉上一版多余的旧行
}

// [2026-11-27 v2 书页快照] 整页"正在索引"界面绘制(见 .h 注释)。
//   文本字体统一 cachedFontId(阅读器当前字体) + lineAdvancePx_(当前行距) +
//   cachedOrientedMarginLeft(当前边距) —— 用户改字体/字号/行距, 索引界面随之一致。
//   绘制顺序: 界面内容(refresh=false 不推屏) → "退出"提示条 → 统一 displayBuffer,
//   避免同帧推两遍(面板白跑波形的多余白闪, 项目既有去重纪律)。
void TxtReaderActivity::drawIndexingUi() {
  const int builtNow = builtIndexPages();
  int pct = -1;  // 无目标页(罕见路径)不画进度条
  if (jumpTargetPage_ > 0) {
    pct = builtNow * 100 / (jumpTargetPage_ + 1);  // 与节流重绘同一公式, EOF 短书收敛到 100
    if (pct > 100) pct = 100;
  }
  const char* timeHint =
      txt ? GUI.indexingTimeHint(static_cast<size_t>(txt->getFileSize())) : nullptr;
  {  // indexPreviewLines_ 读取与 loop 任务采样串行化(持锁绘制, 与 renderAnchorPage 同纪律)
    std::lock_guard<std::recursive_mutex> lk(indexMutex_);
    GUI.drawIndexingScreen(renderer, tr(STR_INDEXING), txt ? txt->getTitle().c_str() : nullptr,
                           cachedFontId, lineAdvancePx_, cachedOrientedMarginLeft,
                           &indexPreviewLines_,
                           builtNow + 1, jumpTargetPage_ > 0 ? jumpTargetPage_ + 1 : -1,
                           pct, timeHint, /*refresh=*/false);
  }
  // 底部按键提示: 仅"退出"槽位(btn1=Back)。绘制受 SETTINGS.showButtonLabels 总闸控制;
  //   点击合成由 suppressesHintBarTaps() 在本画面放行(索引期间可点"退出"中断)。
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}

bool TxtReaderActivity::loadPageAtOffset(size_t offset, std::vector<std::string>& outLines, size_t& nextOffset,
                                        const bool allowInputSampling, bool* outStartsMidPara) {
  outLines.clear();
  if (outStartsMidPara) *outStartsMidPara = false;  // 默认段首(读失败兜底=旧行为)
  const size_t fileSize = txt->getFileSize();

  if (offset >= fileSize) {
    return false;
  }

  // Read a chunk from file
  size_t chunkSize = std::min(CHUNK_SIZE, fileSize - offset);
  // [2026-10-23 修复] 复用成员缓冲 chunkBuf_, 不再每页 malloc/free 8KB:
  //   预建索引全本排版时(本设备大字号 ~1200 页)1212 次 8KB malloc/free 会把 300KB/无 PSRAM 紧堆
  //   搅碎(largest 连续块 < 8KB), 导致后续渲染再 malloc(8192) 失败 → 空白页。
  //   仅当容量不足时 resize(首建全本时一次性扩到 CHUNK_SIZE+1), 之后 resize 到更小 chunkSize 不重新分配, 无碎片。
  if (chunkBuf_.size() < chunkSize + 1) {
    chunkBuf_.resize(chunkSize + 1);
  }
  uint8_t* buffer = chunkBuf_.data();

  if (!txt->readContent(buffer, offset, chunkSize)) {
    return false;
  }
  buffer[chunkSize] = '\0';

  // [2026-10-23 顺序读] 编码探测 / 字体预热抽离为 detectEncodingIfNeeded / primeFontIfSd,
  //   与 buildIndexStreaming 共用, 避免重复实现(逻辑与旧内联版本完全一致)。
  detectEncodingIfNeeded();
  primeFontIfSd(reinterpret_cast<const char*>(buffer), chunkSize);

  // [2026-11-28 跨页段落续行缩进误判修复] 判"页首源行是否真段首": 读 offset 前一字符,
  //   是换行(LF) = 新源行 = 段首; 是正文字节 = 上一页折过来的续行 = 非段首(不加缩进)。
  //   栈上 2 字节零分配, 每页一次额外 1-2B SD 读(毫秒级, 摊在翻页里无感)。
  //   读失败兜底: 维持段首判定(=旧行为), 不比改动前差。
  bool firstIsPara = true;
  if (offset > 0) {
    const bool isUtf16 = (sourceEncoding_ == encoding::Type::Utf16Le ||
                          sourceEncoding_ == encoding::Type::Utf16Be);
    const size_t preOff = isUtf16 ? offset - 2 : offset - 1;
    const size_t preLen = isUtf16 ? 2 : 1;
    uint8_t pre[2] = {0, 0};
    if (txt->readContent(pre, preOff, preLen)) {
      firstIsPara = isUtf16 ? ((sourceEncoding_ == encoding::Type::Utf16Le)
                                   ? (pre[0] == '\n' && pre[1] == '\0')
                                   : (pre[0] == '\0' && pre[1] == '\n'))
                            : (pre[0] == '\n');
    }
  }
  if (outStartsMidPara) *outStartsMidPara = !firstIsPara;

  size_t pos = 0;
  // [2026-10-23 顺序读] 解析逻辑抽离到 layoutPageFromBuffer(与顺序读建索引共用同一套断行/换行/解码)。
  //   allowPartialFirstLine=true: 本函数用于"跳到任意 offset"的 seek 路径, 保留旧行为(首行跨 8KB
  //   边界时按当前 8KB 硬分, 下次调用从 offset+pos 重读续排), 分页结果与旧逻辑逐字节一致。
  bool laid = layoutPageFromBuffer(buffer, chunkSize, offset, fileSize, 0, outLines, &pos,
                                   /*allowPartialFirstLine=*/true, allowInputSampling,
                                   /*outVisualLineSrc=*/nullptr, firstIsPara);

  nextOffset = offset + pos;

  // Make sure we don't go past the file
  if (nextOffset > fileSize) {
    nextOffset = fileSize;
  }

  // [2026-10-23] buffer 已是成员 chunkBuf_(复用, 不在此释放), 这里不再 free

  return laid;
}

// 【作用】取 indexMutex_(递归锁), 等锁期间按需补采样按键(见头文件注释)。
std::unique_lock<std::recursive_mutex> TxtReaderActivity::lockIndex(const bool allowInputSampling) {
  std::unique_lock<std::recursive_mutex> lk(indexMutex_, std::defer_lock);
  while (!lk.try_lock()) {
    if (allowInputSampling) {
      sampleInputDuringLayout();  // 内部 20ms 节流, 不会刷屏式采样
    }
    vTaskDelay(5);  // 让出 CPU: 持锁者(渲染任务)正排版, 同时把采样间隔摊开
  }
  return lk;
}

// 【作用】[2026-11-27 响应性修复] 排版期间补采样按键, 把采到的按下/松开沿【锁存】下来。
// 【为什么】main.cpp 每轮主循环只调一次 gpio.update(), 而 InputManager 的沿只在"两次采样
//   的电平差"上产生 → 阅读器排一整页(~1.3s)/建索引一页时, 阻塞窗口内"按下又松开"的
//   短按完全无痕 → 用户表现为"按键按很多遍才响应一次"(真机: [LOOP] New max loop duration:
//   1359 ms (activity: 1355 ms))。
// 【节流】内部按 kLayoutSampleIntervalMs(20ms) 节流: InputManager 的沿需要"同一电平在两次
//   采样上稳定 >5ms"才提交(去抖), 采样间隔必须明显小于一次点按时长(~60-150ms)。
// 【线程】只在主循环任务调用(渲染任务不得采样 —— InputManager 非线程安全)。
//   调用点已保证"本帧的按键边沿已被 loop() 消费完", 故补采样不会与本帧判定重复。
// 【入参】无。【返回值】无。
void TxtReaderActivity::sampleInputDuringLayout() {
  const uint32_t now = millis();
  if (now - lastLayoutSampleMs_ < kLayoutSampleIntervalMs) {
    return;
  }
  lastLayoutSampleMs_ = now;
  mappedInput.sampleDuringBlocking();  // 采样 + 锁存(见 MappedInputManager::sampleDuringBlocking)
}

// 【作用】读"阻塞期锁存"的翻页沿(上一页)。见头文件注释。
bool TxtReaderActivity::latchedPageTurnPrev() const {
  const bool usePress = SETTINGS.longPressButtonBehavior == SETTINGS.OFF;
  const auto hit = [&](MappedInputManager::Button b) {
    return usePress ? mappedInput.latchedWasPressed(b) : mappedInput.latchedWasReleased(b);
  };
  return hit(MappedInputManager::Button::Up) || hit(MappedInputManager::Button::PageBack) ||
         hit(MappedInputManager::Button::Left);
}

// 【作用】读"阻塞期锁存"的翻页沿(下一页)。见头文件注释。
bool TxtReaderActivity::latchedPageTurnNext() const {
  const bool usePress = SETTINGS.longPressButtonBehavior == SETTINGS.OFF;
  const auto hit = [&](MappedInputManager::Button b) {
    return usePress ? mappedInput.latchedWasPressed(b) : mappedInput.latchedWasReleased(b);
  };
  return hit(MappedInputManager::Button::Down) || hit(MappedInputManager::Button::PageForward) ||
         hit(MappedInputManager::Button::Right);
}

// [2026-11-27 方案C·现场反排] 求锚定链当前位置 off 的前一页起点(见 .h 声明处完整设计注释)。
// 【原理】贪心断行逐字只依赖"行内剩余内容 + 行宽", 与分页起点无关 → 视觉行序列全局一致。
//   往前读窗口 [off-w, off)(off 恰是窗口尾=行首, 窗口内全部源行完整), 行首对齐后顺序排版
//   数视觉行(layoutPageFromBuffer + outVisualLineSrc 出参), 游标自然推进到窗口尾即停 ——
//   off 前倒数第 linesPerPage 个视觉行起点 = 全局前页起点。
// 【为何不数硬换行】软断行(超长段落折行)的视觉行数 ≠ 硬行数, 字节级 '\n' 计数会漂移;
//   必须走与正向排版同一套断行代码(本函数复用 layoutPageFromBuffer), 口径零漂移。
// 【漂移防御】本函数只算候选; renderAnchorPage 消化段拿到候选后排一页, 页末 != 原 off
//   即视为漂移 → 撤销链头原地不动(绝不渲染错位页)。
// 【窗口自适应】2K/4K/8K 逐档: 常态中文书 2K ≈ 30+ 视觉行足够; 超长段落(软断行折叠比高)
//   行数不足时扩窗重试。三档都失败(如 8K 无换行的超长行) → 放弃本轮反排。
bool TxtReaderActivity::reverseScanPrevPageStart(const size_t off, size_t& outPrevStart) {
  if (!txt || linesPerPage <= 0 || off == 0) return false;  // 书头/未初始化: 无前页
  // 堆闸门(2026-11-27 内存纪律): 行偏移表(≤8K 窗口 ≈ 200 视觉行 × 8B ≈ 1.6KB)+排版临时
  //   分配都要 largest 伸手 —— 反排是"翻上一页"的功能项, 堆紧时宁可放弃本轮(原地不动),
  //   绝不把堆切到字形闸门之下。
  if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 6u * 1024u) {
    LOG_INF("TRS", "[ANCHOR] reverse scan skip: largest < 6KB");
    return false;
  }
  detectEncodingIfNeeded();  // 幂等: 阅读态必已探测; 防御性兜底
  const size_t fileSize = txt->getFileSize();
  const bool isUtf16 = (sourceEncoding_ == encoding::Type::Utf16Le ||
                        sourceEncoding_ == encoding::Type::Utf16Be);

  // 窗口自适应: 2K → 4K → 8K(≤ off 且 ≤ chunkBuf_ 容量)。w 恒为偶数(UTF-16 2 字节对齐:
  // off 是行首必偶对齐, w 偶 → base=off-w 偶 ✔)。
  const size_t kWins[] = {2048, 4096, 8192};
  for (const size_t wRaw : kWins) {
    const size_t w = std::min(std::min(wRaw, off), (size_t)CHUNK_SIZE);
    const size_t base = off - w;
    if (chunkBuf_.size() < w + 1) {
      chunkBuf_.resize(w + 1);  // 复用成员缓冲(与正向排版同款纪律, 容量只增不减不碎片化)
    }
    if (!txt->readContent(chunkBuf_.data(), base, w)) {
      return false;  // SD 读失败: 本轮放弃(消化段丢弃欠账, 下次按键重试)
    }

    // 行首对齐: 窗口头可能在行中 → 跳到窗口内第一个行首(第一个 '\n' 之后)。
    //   【为什么必须对齐】视觉行断行逐字贪心, 从"行中"起排会产出与全局不同的首行折行。
    bool aligned = false;
    size_t pos = 0;
    if (isUtf16) {
      for (size_t i = 0; i + 1 < w; i += 2) {
        const bool isLf = (sourceEncoding_ == encoding::Type::Utf16Le)
                              ? (chunkBuf_[i] == '\n' && chunkBuf_[i + 1] == '\0')
                              : (chunkBuf_[i] == '\0' && chunkBuf_[i + 1] == '\n');
        if (isLf) { pos = i + 2; aligned = true; break; }
      }
    } else {
      for (size_t i = 0; i < w; i++) {
        if (chunkBuf_[i] == '\n') { pos = i + 1; aligned = true; break; }
      }
    }
    if (!aligned || pos >= w) continue;  // 窗口内无换行(超长行) → 扩窗重试

    // 数行趟: 顺序排版(每页 linesPerPage 视觉行返回一次), 直到游标到达窗口尾(= off)。
    //   off 恰是窗口尾且是行首 → 窗口内所有源行完整, off 源行完全在窗口外, 排版自然止于 off。
    std::vector<size_t> vstarts;
    vstarts.reserve(96);  // 2K 窗口 ≈ 30+ 视觉行, 8K ≈ 200; 预留免中途扩容(紧堆纪律)
    std::vector<std::string> lines;  // 每页行容器(循环内复用)
    bool reached = false;
    while (pos < w) {
      size_t nextPos = 0;
      lines.clear();
      if (!layoutPageFromBuffer(chunkBuf_.data(), w, base, fileSize, pos, lines, &nextPos,
                                /*allowPartialFirstLine=*/true, /*allowInputSampling=*/false,
                                &vstarts, /*firstLineIsParaStart=*/true)) {
        break;  // 无产出(异常): 放弃本档
      }
      if (nextPos <= pos) break;  // 无进展防死循环
      pos = nextPos;
      if (pos >= w) { reached = true; break; }  // 游标到达窗口尾(= off)
    }
    if (!reached || vstarts.size() < static_cast<size_t>(linesPerPage)) {
      continue;  // 行数不足(软断行折叠比高) → 扩窗重试
    }
    // off 前倒数第 linesPerPage 个视觉行起点 = 前页起点(全局一致)。
    outPrevStart = base + vstarts[vstarts.size() - static_cast<size_t>(linesPerPage)];
    LOG_INF("TRS", "[ANCHOR] reverse scan: off=%u w=%u -> prevStart=%u (visual lines=%u)",
            (unsigned)off, (unsigned)w, (unsigned)outPrevStart, (unsigned)vstarts.size());
    return true;
  }
  LOG_INF("TRS", "[ANCHOR] reverse scan failed: no candidate window covers off=%u", (unsigned)off);
  return false;
}

// [2026-10-23 顺序读] 编码探测抽离: 首次调用读文件头至多 4KB 探测 sourceEncoding_, 之后幂等 no-op。
//   与旧 loadPageAtOffset 内联逻辑完全一致(含 UTF-16 BOM / GBK·SJIS 判定, 以及读头失败兜底探当前 chunk)。
// [2026-10-26 探测期 OOM 守卫] 《良陈美锦》开书秒崩(abort@__cxa_throw, addr2line: detect→
//   evaluateCandidate→appendDbcs→_M_mutate→operator new): 试解码的 decoded 峰值需求
//   (4KB 试样 reserve+扩容瞬时 old+new ≈ 24KB 连续块)在开书瞬间紧堆下拿不出来 →
//   -fno-exceptions 无 handler 直接 terminate。本函数是 10-24 layout 路径守卫的漏网点
//   (探测路径没有同款堆水位预检)。修法与项目惯例一致: 按最大连续空闲块分档降级试样,
//   极端时跳过探测落 Unknown(Utf8 直通, 乱码但绝不崩)。配合 Encoding.cpp reserve 上界
//   2×→3× 修正(消除中途扩容), 4KB 档峰值降到一次性 ~12KB。
void TxtReaderActivity::detectEncodingIfNeeded() {
  if (encodingDetected_) {
    return;
  }
  const size_t fileSize = txt->getFileSize();
  size_t headLen = fileSize > 4096 ? 4096 : fileSize;
  // 作用: heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) -> size_t, 最大连续可分配块。
  //   试解码需要一次性 ~12KB(4KB 档)连续块, 按堆水位分档降级试样大小。
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (largest < 8 * 1024) {
    // 极端紧张: 跳过探测。Unknown 在 primeFontIfSd/layout 路径均按 UTF-8 直通处理,
    // GBK 书会显示乱码, 但开书/阅读全程零额外分配, 绝不崩。下次开书堆恢复即可正常探测。
    LOG_ERR("TRS", "detectEncoding: heap too low (largest=%u), skip detect -> Unknown", (unsigned)largest);
    sourceEncoding_ = encoding::Type::Unknown;
    encodingDetected_ = true;
    return;
  }
  if (largest < 16 * 1024) {
    headLen = headLen > 2048 ? 2048 : headLen;  // 中档: 2KB 试样(reserve ~6KB)
  } else if (largest < 24 * 1024) {
    headLen = headLen > 3072 ? 3072 : headLen;  // 次档: 3KB 试样(reserve ~9KB)
  }  // else: 4KB 试样(12KB reserve, 现状)
  if (headLen > 0) {
    uint8_t* head = static_cast<uint8_t*>(malloc(headLen + 1));
    if (head) {
      if (txt->readContent(head, 0, headLen)) {
        sourceEncoding_ = encoding::detect(head, headLen);
      } else {
        // 读文件头失败: 兜底探当前 chunk(至少不比改动前差)。[2026-10-26] chunk 试样
        // 同样受上面分档约束(headLen 已按堆水位降档), 不再无守卫直探 8KB。
        sourceEncoding_ = encoding::detect(chunkBuf_.data(), headLen < chunkBuf_.size() ? headLen : chunkBuf_.size());
      }
      free(head);
    } else {
      // malloc 失败: 兜底探当前 chunk(同上受分档约束)
      sourceEncoding_ = encoding::detect(chunkBuf_.data(), headLen < chunkBuf_.size() ? headLen : chunkBuf_.size());
    }
  } else {
    sourceEncoding_ = encoding::detect(chunkBuf_.data(), chunkBuf_.size());
  }
  encodingDetected_ = true;
  LOG_INF("TRS", "TXT source encoding: %s (sample=%u, largestAtDetect=%u)", encoding::typeName(sourceEncoding_),
          (unsigned)headLen, (unsigned)largest);
}

// [2026-10-23 顺序读] SD 卡字体 advance 表预热抽离: 用窗口码位预热(非 UTF-8 先转码), 与旧逻辑一致。
void TxtReaderActivity::primeFontIfSd(const char* data, size_t len) {
  if (!renderer.isSdCardFont(cachedFontId)) {
    return;
  }
  if (sourceEncoding_ == encoding::Type::Utf8 || sourceEncoding_ == encoding::Type::Unknown) {
    renderer.ensureSdCardFontReady(cachedFontId, data, /*styleMask=*/0x01);
  } else {
    // 非 UTF-8: 必须拿【解码后】的码位去预热 advance 表(理由见旧注释)。
    // [2026-10-24 内存修复] -fno-exceptions 下 std::string::reserve 增长 OOM 会直接 terminate→abort,
    //   不能靠 try/catch。先查最大连续空闲块能否容纳 primed 缓冲(len*2 字节); 不够则跳过整段预热
    //   (advance 表渲染期 onGlyphMiss 懒建, 行为等价, 仅首屏稍慢), 绝不崩。
    //   [2026-10-24 二次加固] 判据加 2KB 余量: reserve(len*2) 实际还需 1 字节 '\0' + malloc 块头,
    //   原 largest >= len*2 在边界上会放过实际失败的分配(与 layoutPageFromBuffer 解码闸门同款漏洞)。
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= len * 2 + 2048) {
      std::string primed;
      primed.reserve(len * 2);
      encoding::decodeToUtf8(reinterpret_cast<const uint8_t*>(data), len, sourceEncoding_, primed);
      renderer.ensureSdCardFontReady(cachedFontId, primed.c_str(), /*styleMask=*/0x01);
    }
    // else: 堆不够, 跳过预热(advance 表渲染期懒建)
  }
}

// [2026-10-23 顺序读] 从窗口 buf[len](对应文件绝对区间 [absBase, absBase+len)) 的 startPos 起排"一页"。
//   写入 outLines; *nextPos = 页末游标(下一页起点 = absBase + *nextPos)。
//   allowPartialFirstLine=false(顺序读用): 首行跨窗口边界且非 EOF 时返回 false, 交调用方续读补齐, 避免半行漂移。
//   allowPartialFirstLine=true(seek 用): 保留旧行为, 首行跨边界也按当前窗口硬分。
//   编码探测 / 字体预热由调用方负责, 本函数只做"字节→页"的断行 / 换行 / 解码排版, 与旧 loadPageAtOffset 同款。
bool TxtReaderActivity::layoutPageFromBuffer(const uint8_t* buffer, size_t len, size_t absBase,
                                            size_t fileSize, size_t startPos,
                                            std::vector<std::string>& outLines, size_t* nextPos,
                                            bool allowPartialFirstLine, bool allowInputSampling,
                                            std::vector<size_t>* outVisualLineSrc,
                                            bool firstLineIsParaStart) {
  outLines.clear();
  if (startPos >= len) {
    *nextPos = startPos;
    return false;
  }

  // [2026-11-25 v5·版式补齐] 词间距/字间距/段落缩进参数(整页排版恒定, 进源行循环前取一次;
  //   indent 基准字"正"的宽度即一个汉字宽, 首行缩进 = paraIndentChars × 它)。
  const float wordScale = txtWordScale();
  const int letterSp = SETTINGS.effLetterSpacingPx();
  // [2026-11-28 断句接入 TXT] 生效值走 eff*(本书样式遮罩口径与其它版式项一致)。
  const bool hyphOn = SETTINGS.effHyphenation() != 0;
  const int indentPx =
      (SETTINGS.effParaIndentChars() > 0)
          ? SETTINGS.effParaIndentChars() * renderer.getTextAdvanceX(cachedFontId, "\xe6\xad\xa3",  // "正"
                                                                EpdFontFamily::REGULAR)
          : 0;

  size_t pos = startPos;

  // UTF-16 是 2 字节定长单元(LE: 低字节在前 / BE: 高字节在前), 换行符是 2 字节的
  //   LF 单元(LE: 0A 00 / BE: 00 0A), 而非单字节 0x0A。下面断行推进必须按 2 字节走,
  //   否则只跳过 LF 的低字节、漏掉其后的 00 高字节, 第二行起整段错位 1 字节 -> 全乱。
  const bool isUtf16 = (sourceEncoding_ == encoding::Type::Utf16Le ||
                        sourceEncoding_ == encoding::Type::Utf16Be);

  // [2026-11-28 跨页段落续行缩进误判修复] 本调用首源行(位于 absBase+startPos)是否真段首:
  //   startPos > 0: 前一字符就在本窗口里 —— 是换行(LF) = 新源行 = 段首; 是正文字节 =
  //                 折行/页满硬切续点 = 非段首(上一页没排完折过来的)。
  //   startPos == 0: absBase==0 恒段首(文件头); absBase>0 用调用方传入的判定
  //                 (窗口里没有 absBase-1 那个字节, loadPageAtOffset 读文件前一字节判断)。
  //   旧逻辑恒按"调用首行=段首"处理 → 跨页长段落续页首行被误加缩进, 且缩进收窄可用宽
  //   还会改变折行点(分页跟着偏)。三条调用链(seek 渲染/顺序建索引/方案C 反排)共用本规则。
  const bool callFirstLineIsParaStart = [&]() {
    if (startPos > 0) {
      if (isUtf16) {
        return (sourceEncoding_ == encoding::Type::Utf16Le)
                   ? (buffer[startPos - 2] == '\n' && buffer[startPos - 1] == '\0')
                   : (buffer[startPos - 2] == '\0' && buffer[startPos - 1] == '\n');
      }
      return buffer[startPos - 1] == '\n';  // 单字节系(UTF-8/GBK/SJIS): LF 恒 1 字节 0x0A
    }
    return (absBase == 0) ? true : firstLineIsParaStart;
  }();

  while (pos < len && static_cast<int>(outLines.size()) < linesPerPage) {
    // [2026-11-27 响应性修复] 排版期补采样按键(仅主循环任务的调用链): 单页排版实测 ~1.3s,
    //   期间主循环不再调 gpio.update() → InputManager 只在"两次采样的电平差"上产生沿 →
    //   阻塞窗口内"按下又松开"的短按整段丢失(用户: 按键按很多遍才响应一次)。
    //   本行是"整行放得下"的快路径(不走下面的逐字贪心循环), 故在此补一次采样。
    if (allowInputSampling) {
      sampleInputDuringLayout();
    }
    // Find end of line
    size_t lineEnd = pos;
    if (isUtf16) {
      // 作用: 按 2 字节单元扫描换行符(LF)。UTF-16LE 的换行是 0A 00、UTF-16BE 是 00 0A;
      //       单字节扫 0x0A 会误伤"低字节恰好为 0A"的汉字, 且即便找到 LF 也漏掉紧随的
      //       高字节 00, 导致后续错位。逐 2 字节比对 LF 单元, 找到即停; 越界则视为到末尾。
      while (lineEnd + 1 < len) {
        const bool isLf =
            (sourceEncoding_ == encoding::Type::Utf16Le)
                ? (buffer[lineEnd] == '\n' && buffer[lineEnd + 1] == '\0')  // LE: 0A 00
                : (buffer[lineEnd] == '\0' && buffer[lineEnd + 1] == '\n');  // BE: 00 0A
        if (isLf) break;
        lineEnd += 2;
      }
      if (lineEnd + 1 >= len) lineEnd = len;  // 未命中 LF: 当作本块末尾
    } else {
      while (lineEnd < len && buffer[lineEnd] != '\n') {
        lineEnd++;
      }
    }

    // Check if we have a complete line
    bool lineComplete = (lineEnd < len) || (absBase + lineEnd >= fileSize);

    if (!lineComplete && static_cast<int>(outLines.size()) > 0) {
      // Incomplete line and we already have some lines, stop here
      break;
    }
    // [2026-10-23 顺序读] 首行跨窗口边界且非 EOF: 顺序读返回 false 交调用方续读补齐,
    //   避免把半行硬分进当前页(分页偏移漂移)。seek 路径 allowPartialFirstLine=true 跳过此分支。
    if (!lineComplete && outLines.empty() && !allowPartialFirstLine) {
      *nextPos = pos;
      return false;
    }

    // Calculate the actual length of line content in the buffer (excluding newline)
    size_t lineContentLen = lineEnd - pos;

    // Check for carriage return (CR)。UTF-16 下 CR 是 2 字节单元(LE: 0D 00 / BE: 00 0D),
    //   必须比对整个单元, 否则会漏掉紧跟 00 高字节(把 CR 当成正文解码出多余 U+000D)。
    bool hasCR = false;
    if (lineContentLen > 0) {
      if (isUtf16 && lineContentLen >= 2) {
        hasCR = (sourceEncoding_ == encoding::Type::Utf16Le)
                    ? (buffer[pos + lineContentLen - 2] == '\r' && buffer[pos + lineContentLen - 1] == '\0')
                    : (buffer[pos + lineContentLen - 2] == '\0' && buffer[pos + lineContentLen - 1] == '\r');
      } else if (!isUtf16) {
        hasCR = (buffer[pos + lineContentLen - 1] == '\r');
      }
    }
    size_t displayLen = hasCR ? lineContentLen - (isUtf16 ? 2 : 1) : lineContentLen;

    // Extract line content for display (without CR/LF)
    // [2026-10-24 OOM 加固③·line 本体] line 构造即分配 displayLen 字节(无换行长段可达整个 8KB
    //   窗口), 它发生在下方两道解码闸门之前且自身无任何闸门 —— 堆不够即 abort(-fno-exceptions
    //   下 throw=terminate)。事前查堆: 不够则本行留空按空行处理(下方 do-while 走段落分隔路径,
    //   偏移仍按 lineEnd 正确推进), 绝不崩。+64 = malloc 块头/对齐余量。
    std::string line;
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= displayLen + 64) {
      line.assign(reinterpret_cast<const char*>(buffer + pos), displayLen);
    }

    // 作用: 非 UTF-8 源(GBK / Shift-JIS)在【行】级别解码成 UTF-8。
    //       之所以不整块转码: 下面的 lineBytePos / pos 全部按【原始字节】推进,
    //       用来算出下一页的文件偏移(nextOffset 会写进 pageOffsets); 一旦整块
    //       转码, 字节数与 fileSize 就不是一个坐标系了, 翻页会漂移。
    //       lineMap 记下"输出字节 -> 源字节"的对照, 断行后据此精确回算消耗量。
    //       按 \n 切行是安全的: GBK/SJIS 的首字节 >= 0x81、尾字节 >= 0x40,
    //       都不可能是 0x0A, 与 UTF-8 的多字节序列同理。
    std::vector<uint16_t> lineMap;
    // [2026-10-26 v8] 跳过坏字节计数: 解码层(appendDbcs)对无法映射的源字节不再产出
    //   U+FFFD 而是直接跳过, skippedBytes = 本行"解不出来"的源字节数, 供下方垃圾区判据。
    //   非 DBCS 源(Utf8/Unknown/Utf16)不解码或恒等映射, 恒为 0(判据天然不触发)。
    size_t skippedBytes = 0;
    if (!line.empty() && sourceEncoding_ != encoding::Type::Utf8 &&
        sourceEncoding_ != encoding::Type::Unknown) {
      // [2026-10-24 内存修复] -fno-exceptions 下 std::string/std::vector 增长 OOM 会直接 terminate→abort,
      //   不能靠 try/catch(编译也过不了)。先估"解码缓冲(decoded) + 字节映射表(lineMap)"所需最大
      //   连续块; 超过当前 heap_caps 最大连续空闲块则跳过本行解码(line 留空 → 下面按空源行处理,
      //   翻页偏移经 lineEnd 仍正确推进), 绝不崩。短行(decodedMax+mapMax 远小于健康 largest)直接
      //   解码, 免逐行堆遍历开销。
      //   [2026-10-26 上界修正] 旧预算按"正常 GBK 文本"(decoded ≤1.5×源、map 1.5×源条目)估算,
      //   在 U+FFFD 风暴(坏文件垃圾区: 每 1 源字节 → 3B UTF-8 + 3 条映射)下严重不足 →
      //   decodeToUtf8 内部 lineMap reserve 后仍中途 _M_realloc_append → new 失败 abort
      //   (2026-10-26 14:40 崩溃, addr2line: appendDbcs:199→emitCodepoint:142)。最坏上界:
      //   decoded ≤ 3L+1 字节、map ≤ (3L+2) 条目×2B —— 按 3× 重算, 超预算的行留空降级。
      const size_t decodedMax = line.size() * 3 + 16;
      const size_t mapMax = (line.size() * 3 + 2) * 2;
      // [2026-10-24 二次加固·跳页 abort 真因] 原判据 largest >= decodedMax+mapMax 在边界上会漏:
      //   decoded 是 std::string(reserve 实际多要 1 字节 '\0'), 且每次 malloc 有块头/对齐开销;
      //   decoded 与 lineMap 是两次独立分配(不可能同块), decoded.reserve 先从最大连续块切走一块,
      //   随后 decodeToUtf8 内部 lineMap->reserve 再要一块时可能只差几十字节 -> 抛 bad_alloc ->
      //   本工程 -fno-exceptions, throw 即 abort(2026-10-24 跳 3332 页崩溃 backtrace 已 addr2line
      //   证实: vector<uint16_t>::reserve @ Encoding.cpp:286 <- 本函数 :735 <- extendIndexToJumpTarget)。
      //   加固: ① 首道闸门加 2KB 余量; ② decoded.reserve 之后、decodeToUtf8 之前重测一次最大连续块
      //   (此刻 decoded 已切走最大块, lineMap 需要的是"另一块" mapMax 连续空间)。不够则跳过本行解码
      //   (line 留空 -> 按空源行处理, 翻页偏移经 lineEnd 仍正确推进), 绝不崩。
      constexpr size_t kDecodeGateMargin = 2048;
      if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >=
          decodedMax + mapMax + kDecodeGateMargin) {
        std::string decoded;
        decoded.reserve(decodedMax);  // 一个源字节最多膨胀成 3 字节 UTF-8
        if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= mapMax + 1024) {
          encoding::decodeToUtf8(reinterpret_cast<const uint8_t*>(line.data()), line.size(),
                                 sourceEncoding_, decoded, &lineMap, &skippedBytes);
          line.swap(decoded);
        } else {
          line.clear();  // decoded 切块后剩余连续块容不下 lineMap: 跳过解码(不崩溃)
        }
      } else {
        line.clear();  // 堆不够: 本行留空, 跳过解码与建表(不崩溃)
      }
    }

    // [2026-10-26 v8 防闪退·垃圾文本降级·跳过坏字节版] 检出"跳过率风暴"行并降级为空行。
    //   【为什么】坏文件(如《良陈美锦》2MB 二进制垃圾区)逐行解码时几乎每字节都无法映射
    //   (v8 起解码层直接跳过不产出)。若整行垃圾照常进排版: 解出来的随机假汉字会触发字形
    //   miss 风暴(onGlyphMiss → SD 读 → 缓存淘汰风暴), 淘汰风暴把跨核 UAF 的竞争窗口
    //   (方案B 墓碑只是收窄非归零)从理论撞成 9s 必崩。与其收窄窗口, 不如拆引爆器:
    //   跳过率过高的行【清空按空行降级】—— 不进渲染、不触发 miss, 偏移仍经 lineEnd
    //   正确推进(下方 line.empty() 分支 pos = lineEnd + 1), 分页不漂移。
    //   【判据】源行 ≥24B 且跳过字节占比 ≥60%(skippedBytes/line.size(), 整数运算免浮点)。
    //   正常书偶发个别坏字节(占比通常 <10%)不受影响; 阈值 60% 只拦"整行都是垃圾"的风暴行。
    //   UTF-8 源不解码(恒等映射), skippedBytes 恒 0, 本判据天然不触发。
    //   【线程】本函数可能跑在 render 任务(core1), 置位 textDecodeFailed_ 由 loop()(core0)
    //   消费弹提示 —— bool 跨核良性竞态, 最坏提示晚一帧。
    if (line.size() >= 24 && skippedBytes * 5 >= line.size() * 3) {  // 跳过率 ≥ 60%
      if (!textDecodeFailed_) {
        LOG_INF("TRS", "garbage text detected: skipped %u/%u src bytes on a line; blanking (decode failed)",
                (unsigned)skippedBytes, (unsigned)line.size());
      }
      textDecodeFailed_ = true;
      line.clear();  // 本行按空行降级: 不渲染、不触发字形 miss, 偏移仍正确推进
    }

    // Track position within this source line (in bytes from pos)
    size_t lineBytePos = 0;

    // Emit at least one visual line for each source line (including blank lines),
    // then continue with wrapping when needed.
    // [2026-11-25 v5·版式补齐] 段落首行判定: 本源行是"页首行"或"空行后的行"即段落首
    //   (与 renderPage 绘制侧判定同一规则); 跨页段落的续页首行会被误判为段首(无跨页状态
    //   可用, 接受此瑕疵)。
    // [2026-11-28 跨页段落续行缩进误判修复] 段首判定: 本源行是"段首"才允许首行缩进。
    //   本调用首个源行用 callFirstLineIsParaStart(页起点前一字符判定, 见函数头部注释);
    //   outLines.empty() 恰在首个源行时为真(首个源行至少产出一条视觉行或空行)。
    //   后续源行沿用旧规则: 上一视觉行是空行 = 前一段结束 = 本行是新段段首。
    const bool sourceAtParaStart =
        outLines.empty() ? callFirstLineIsParaStart : outLines.back().empty();
    bool firstVisualLine = true;
    do {
      // 段首行缩进: 仅本源行首个视觉行、且行首无自带空白时, 可用宽收窄 indentPx。
      int availWidth = viewportWidth;
      if (firstVisualLine && sourceAtParaStart && !line.empty() && !txtHasLeadingWhitespace(line)) {
        availWidth -= indentPx;
      }
      firstVisualLine = false;

      if (line.empty()) {
        // 段落分隔: 至少 1 行空白; 若开启"段距"(extraParagraphSpacing)再追加 extraParagraphBlankLines_ 行空白。
        outLines.emplace_back();
        if (outVisualLineSrc) outVisualLineSrc->push_back(pos + lineBytePos);
        for (int i = 0; i < extraParagraphBlankLines_; ++i) {
          outLines.emplace_back();
          if (outVisualLineSrc) outVisualLineSrc->push_back(pos + lineBytePos);
        }
        break;
      }

      // [2026-11-25 v5·版式补齐] 行宽改走修正测量(词间距空格缩放差 + 字间距字符间隙),
      //   快路径条件把"末字后的字间距"也计入(与贪心循环每字 +letterSp 同口径, 偏保守 ≤1px)。
      int lineWidth = txtMeasuredLineWidth(renderer, cachedFontId, line.c_str(), wordScale, letterSp);

      if (lineWidth + (letterSp > 0 ? letterSp : 0) <= availWidth) {
        outLines.push_back(line);
        if (outVisualLineSrc) outVisualLineSrc->push_back(pos + lineBytePos);
        lineBytePos = displayLen;  // Consumed entire display content
        line.clear();
        break;
      }

      // [2026-09-18 性能修复] 原换行点为 O(L^2): 每次 breakPos 左移 1 就 line.substr(0,breakPos) 重新测量
      //   整段前缀(getTextAdvanceX 逐字累加 + 子串分配), 长行(Latin 无空格 / CJK 整行无空格)退化成 L 次前缀
      //   测量, 单页数十行叠加成数百 ms/页 → 打开大书/翻页卡顿。改为【贪心单遍 O(L)】: 逐字累进宽度,
      //   超宽即断; Latin 优先在最近空格断词, CJK(无空格)在字间断 —— 行为与旧逻辑一致, 测量次数从 O(L^2) 降到 O(L)。
      size_t bestBreak = 0;       // 最后一个放得下的字符"末尾"位置(不含)
      int runningW = 0;
      size_t lastSpace = 0;        // 已放得下区域内最近的空格位置(用于 Latin 断词)
      bool seenSpace = false;
      size_t i = 0;
      while (i < line.length()) {
        // [2026-11-27 响应性修复] 逐字贪心断行是排版耗时的大头(~500 字符/页), 按 20ms
        //   间隔补采一次按键(远小于一次点按时长)→ 阻塞窗口内的短按被锁存、不整段丢失。
        if (allowInputSampling) {
          sampleInputDuringLayout();
        }
        const unsigned char c0 = static_cast<unsigned char>(line[i]);
        const size_t charLen = (c0 < 0x80) ? 1 : (c0 < 0xE0) ? 2 : (c0 < 0xF0) ? 3 : 4;
        const size_t adv = (i + charLen <= line.length()) ? charLen : (line.length() - i);
        char oneChar[5] = {0};
        memcpy(oneChar, line.data() + i, adv);
        const int charW0 = renderer.getTextAdvanceX(cachedFontId, oneChar, EpdFontFamily::REGULAR);
        // [2026-11-25 v5] 词间距: ASCII 空格宽按倍率缩放(与绘制逐字路径同一口径)。
        const int charW =
            (c0 == ' ' && adv == 1) ? static_cast<int>(static_cast<float>(charW0) * wordScale) : charW0;
        if (runningW + charW + letterSp > availWidth) break;  // 当前字放不下, 断在它之前
        runningW += charW + letterSp;
        if (line[i] == ' ') { lastSpace = i; seenSpace = true; }
        bestBreak = i + adv;     // 这个字放得下, 推进断点(始终落在 UTF-8 字边界)
        i += adv;
      }
      size_t breakPos = bestBreak;
      // Latin 断词: 放得下区域内有空格则优先断在空格(下一行从空格之后开始, 旧逻辑同语义)
      if (seenSpace && lastSpace > 0 && lastSpace < bestBreak) {
        breakPos = lastSpace;
      }
      // [2026-11-28 断句(英文音节断行)接入 TXT·用户指令"TXT 也实现断句"] 旧行为: 溢出发生在
      //   Latin 词中间时, 要么整词推到下一行(行尾大片留白, 如 "new programming / language"),
      //   要么(行首无空格)在任意字符处硬切。开启断句后: 按 EPUB 引擎同源的音节规则拆词 ——
      //   Hyphenator::breakOffsets(Liang 规则, FLASH 常量零堆常驻; 本调用点每溢出行至多一次,
      //   临时 vector 仅词长量级 ~几百字节), 选"放得下的最宽前缀", 行尾补 '-', 剩余部分
      //   从下一行继续(剩余部分还会再次进入本循环, 超长词可跨多行连续断)。
      //   优先级与 EPUB 一致: 有合法音节断点 → 断词优先于整词下移; 找不到 → 旧行为兜底。
      //   【CJK 零影响】溢出点不是拉丁字母(汉字/标点/空格)时判定不触发, 中文断行与旧版一致。
      //   【语言】TXT 无语言元数据, onEnter 在开启断句时默认挂英文规则(EPUB 进书会按书语言重设)。
      bool insertHyphen = false;
      if (hyphOn && i < line.length()) {
        const auto isLatinLetter = [](unsigned char c) {
          return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        };
        // 溢出点在词中间才断句: 从断点向前回溯词首(必须已有字母画在本行), 向后找词尾。
        //   词首 == 断点 = 整词还没开始画 → 整词下移即可(空间断词旧逻辑), 不需断句。
        size_t ws = i;
        while (ws > 0 && isLatinLetter(static_cast<unsigned char>(line[ws - 1]))) ws--;
        if (ws < i && isLatinLetter(static_cast<unsigned char>(line[i]))) {
          size_t we = i;
          while (we < line.length() && isLatinLetter(static_cast<unsigned char>(line[we]))) we++;
          const std::string word = line.substr(ws, we - ws);  // 本行里该词的完整文本(UTF-8)
          // 口径对齐: runningW 已把词内已放下的字母 [ws, i) 计入, 而前缀宽 w 从 ws 重新量起
          //   → 剩余可用宽 = 可用宽 - runningW + placedW(把重叠段加回来), 否则前缀判定
          //   过度保守(断点比实际能放下的更早, 行尾白白多留几个字母的空)。
          int placedW = 0;
          for (size_t q = ws; q < i;) {
            const unsigned char cc = static_cast<unsigned char>(line[q]);
            const size_t cl2 = (cc < 0x80) ? 1 : (cc < 0xE0) ? 2 : (cc < 0xF0) ? 3 : 4;
            const size_t adv2 = (q + cl2 <= i) ? cl2 : (i - q);
            char one2[5] = {0};
            memcpy(one2, line.data() + q, adv2);
            placedW += renderer.getTextAdvanceX(cachedFontId, one2, EpdFontFamily::REGULAR) + letterSp;
            q += adv2;
          }
          const int remainW = availWidth - runningW + placedW;
          const int hyphenW = renderer.getTextAdvanceX(cachedFontId, "-", EpdFontFamily::REGULAR) + letterSp;
          size_t bestOff = 0;
          bool bestHyphen = true;
          int bestW = -1;
          for (const auto& info : Hyphenator::breakOffsets(word, /*includeFallback=*/false)) {
            const size_t off = info.byteOffset;
            if (off == 0 || off >= word.size()) continue;
            // 前缀宽逐字累加(与贪心循环同口径: 每字 advance + letterSp; 词内无空格, 不涉词间距)
            int w = 0;
            for (size_t q = 0; q < off;) {
              const unsigned char cc = static_cast<unsigned char>(word[q]);
              const size_t cl2 = (cc < 0x80) ? 1 : (cc < 0xE0) ? 2 : (cc < 0xF0) ? 3 : 4;
              const size_t adv2 = (q + cl2 <= off) ? cl2 : (off - q);
              char one2[5] = {0};
              memcpy(one2, word.data() + q, adv2);
              w += renderer.getTextAdvanceX(cachedFontId, one2, EpdFontFamily::REGULAR) + letterSp;
              q += adv2;
            }
            if (info.requiresInsertedHyphen) w += hyphenW;  // 行尾要补可见 '-', 占位计入
            if (w > remainW) continue;                       // 放不下, 换更短前缀
            if (w > bestW) {                                 // EPUB 同规则: 取放得下的最宽前缀
              bestW = w;
              bestOff = off;
              bestHyphen = info.requiresInsertedHyphen;
            }
          }
          if (bestOff > 0) {
            breakPos = ws + bestOff;  // 断词优先于整词下移(EPUB 同优先级)
            insertHyphen = bestHyphen;
          }
        }
      }
      if (breakPos == 0) breakPos = 1;  // 即便首字也超宽, 至少放 1 字, 防死循环

      outLines.push_back(insertHyphen ? line.substr(0, breakPos) + '-' : line.substr(0, breakPos));
      // [2026-11-27 方案C·反排] 本视觉行的源起点 = 源行首 + 已消耗源字节(折行起点)。
      //   与 push_back 同步记录, 供 reverseScanPrevPageStart 数"off 前第 N 个视觉行"。
      if (outVisualLineSrc) outVisualLineSrc->push_back(pos + lineBytePos);

      // Skip space at break point
      size_t skipChars = breakPos;
      if (breakPos < line.length() && line[breakPos] == ' ') {
        skipChars++;
      }
      // 作用: 把"UTF-8 里的推进量"换算回"源文件里的字节推进量"。转码后一个汉字
      //       从 2 字节(GBK)变 3 字节(UTF-8), 若直接把 skipChars 当原始字节累加,
      //       每一页都会多算, 翻几页后就表现为丢字或重复半行。
      //       lineMap 为空 = 没转码(UTF-8 直通), 此时两者恒等, 保持旧行为。
      size_t consumedSrc = skipChars;
      if (!lineMap.empty()) {
        const size_t idx = skipChars < lineMap.size() ? skipChars : lineMap.size() - 1;
        consumedSrc = lineMap[idx];
      }
      lineBytePos += consumedSrc;
      line = line.substr(skipChars);
      if (!lineMap.empty()) {
        // 映射表与剩余文本同步: 丢掉已消耗的前缀, 并把剩下的偏移改成"相对本视觉行"。
        const size_t drop = skipChars < lineMap.size() ? skipChars : lineMap.size();
        lineMap.erase(lineMap.begin(), lineMap.begin() + drop);
        for (auto& v : lineMap) {
          v = static_cast<uint16_t>(v - consumedSrc);
        }
      }
    } while (!line.empty() && static_cast<int>(outLines.size()) < linesPerPage);

    // Determine how much of the source buffer we consumed
    if (line.empty()) {
      // Fully consumed this source line, move past the newline.
      // UTF-16 换行是 2 字节 -> 跳过整个 LF 单元(LE: 0A 00 / BE: 00 0A);
      //   只 +1 会漏掉高字节 00, 下一行起错位 1 字节(本次乱码根因)。
      pos = lineEnd + (isUtf16 ? 2 : 1);
    } else {
      // Partially consumed - page is full mid-line
      // Move pos to where we stopped in the line (NOT past the line)
      pos = pos + lineBytePos;
      break;
    }
  }

  // Ensure we make progress even if calculations go wrong
  if (pos == startPos && !outLines.empty()) {
    // Fallback: at minimum, consume something to avoid infinite loop。
    // UTF-16 下按 2 字节走, 保持与上面一致的字节对齐, 避免后续错位。
    pos = startPos + (isUtf16 ? 2 : 1);
  }

  *nextPos = pos;

  return !outLines.empty();
}

// [2026-10-13 Plan A] 整本同步建索引: 顺序读一次(每段 8KB 进 chunkBuf_, 窗口尾部不足时续读下一段
//   并保留半行前缀), 每个字节只读一次 → 阮陈恩静首开 85s→~6s。排版/换行/编码逻辑全部复用
//   layoutPageFromBuffer(与 seek 路径同款), 分页结果与旧逻辑逐字节一致。
//   【关键修复】旧实现把全部页偏移攒进 RAM 中的 std::vector<size_t> pageOffsets: 大书(数千页)需
//     容量 8192 项 = 32KB 连续块, 而构建期堆被字体 advance 表 / 8KB chunk / 逐字位图碎片吃紧
//     (largest 仅 13.9~15.9KB) → vector 重分配触发 bad_alloc → abort 重启(见 2026-10-13 崩溃)。
//   改为【流式增量落盘】: 先把 index.bin 头(含占位的 count/eof)写出, 页偏移攒满一个小固定缓冲
//     (kStreamFlushCount 项 = 1KB)就一次性 f.write 批写卡, EOF/中止时回 seek 补真实 count+eof;
//     全程 RAM 峰值仅缓冲大小(1KB), 不再需要整块 32KB。构建结束后(堆已恢复)调用 loadPageIndexCache
//     把整本索引读回 pageOffsets 供 render 使用 —— 该路径与"打开已缓存图书"完全一致, 运行时堆健康
//     (largest 31.9~43.9KB)故 reserve(numPages) 可成功, 彻底绕开构建期 OOM。
//   要求 pageOffsets 已含 [0]; 内部设置 eofReached_/totalPages(经 loadPageIndexCache 按落盘 eof 标志回填)。
void TxtReaderActivity::buildIndexStreaming(size_t fileSize) {
  IndexBuildingFlag buildingFlag(indexBuilding_);  // [2026-11-05 并发修复] 全量重建期间让并发 ensurePageBuilt 快速返回
  if (fileSize == 0) {
    totalPages = 1;
    eofReached_ = true;
    savePageIndexCache();
    return;
  }

  // 保证窗口容量 ≥ CHUNK_SIZE+1, 续读时能再 append 一整段 8KB 而不重分配。
  if (chunkBuf_.size() < CHUNK_SIZE + 1) {
    chunkBuf_.resize(CHUNK_SIZE + 1);
  }

  // 初始填充: 读首段 8KB
  const size_t firstRead = std::min(CHUNK_SIZE, fileSize);
  if (!txt->readContent(chunkBuf_.data(), 0, firstRead)) {
    // 首读失败: 维持估算态, 不截断
    LOG_INF("TRS", "buildIndexStreaming: initial read failed; totalPages kept at estimate %d", totalPages);
    savePageIndexCache();
    return;
  }
  chunkBuf_[firstRead] = '\0';
  // [2026-10-23 修正] 编码探测必须在首读之后: 探测正常走"文件头 4KB"(与 loadPageAtOffset 同逻辑),
  //   仅当读头失败才兜底探当前 chunk; 故 chunkBuf_ 先填好首段, 兜底才能拿到真实数据。primeFontIfSd 依赖
  //   sourceEncoding_, 必须在它之前完成探测。
  detectEncodingIfNeeded();
  primeFontIfSd(reinterpret_cast<const char*>(chunkBuf_.data()), firstRead);

  // ---- Plan A: 流式增量落盘, 不在 RAM 攒整本索引 ----
  // [index.bin 头布局, 与 savePageIndexCache 完全一致; 仅末尾两字段(count/eof)先写占位, 结束后回补]
  //   uint32 magic | uint8 version | uint32 fileSize | int32 viewportWidth | int32 linesPerPage |
  //   int32 cachedFontId | int32 cachedScreenMargin | uint8 alignment | uint8 lineSpacingPct |
  //   uint8 paraSpacing | uint8 wordSpacingPct | uint8 letterSpacingPx | uint8 paraIndentChars |
  //   uint32 count(占位) | uint8 eof(占位)。[2026-11-25 v8] 头加 3 字节 → count 位于文件偏移 31, eof 位于 35。
  constexpr size_t kHdrCountOffset  = 31;
  constexpr size_t kHdrEofOffset    = 35;
  constexpr size_t kStreamFlushCount = 256;  // 256 偏移 = 1KB 批写; 7000 页仅 ~28 次 SD 写, 不拖慢开书

  std::string cachePath = txt->getCachePath() + "/index.bin";
  HalFile f;
  if (!Storage.openFileForWrite("TRS", cachePath, f)) {
    // 极罕见(本地缓存目录理应可写): 不落盘, pageOffsets 维持 [0], 由 ensurePageBuilt 按需续建。
    LOG_ERR("TRS", "buildIndexStreaming: open index.bin failed; fallback to partial-index (rebuild on demand)");
    return;
  }

  // 头(末尾两字段占位, 结束后回补)
  serialization::writePod(f, CACHE_MAGIC);
  serialization::writePod(f, CACHE_VERSION);
  serialization::writePod(f, static_cast<uint32_t>(txt->getFileSize()));
  serialization::writePod(f, static_cast<int32_t>(viewportWidth));
  serialization::writePod(f, static_cast<int32_t>(linesPerPage));
  serialization::writePod(f, static_cast<int32_t>(cachedFontId));
  serialization::writePod(f, static_cast<int32_t>(cachedScreenMargin));
  serialization::writePod(f, cachedParagraphAlignment);
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effLineSpacingPct()));
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effExtraParagraphSpacing()));
  // [2026-11-25 v8] 词间距/字间距/段落缩进(三者都改变断行点, 必须进头校验)。
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effWordSpacingPct()));
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effLetterSpacingPx()));
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effParaIndentChars()));
  serialization::writePod(f, static_cast<uint32_t>(0));  // 占位 count, 结束后回补
  serialization::writePod(f, static_cast<uint8_t>(0));   // 占位 eof, 结束后回补

  // 第 0 页起点 = 偏移 0(与旧逻辑 pageOffsets[0]=0 一致); 计入 builtCount。
  uint32_t builtCount = 1;
  serialization::writePod(f, static_cast<uint32_t>(0));

  // 偏移批写缓冲: 攒满 kStreamFlushCount 项一次性写卡, 避免逐条 4 字节写引发 SD 扇区抖动。
  std::vector<uint32_t> flushBuf(kStreamFlushCount);
  size_t flushN = 0;
  auto flushOffsets = [&]() {
    if (flushN == 0) return;
    // 作用: HalFile::write(const void*, size_t) -> size_t: 把一批页偏移(连续 uint32)整块写卡;
    //   单文件顺序写, SdFat 扇区缓存命中, 批量 1KB 仅 1~2 次扇区事务, 开销可忽略。
    f.write(flushBuf.data(), flushN * sizeof(uint32_t));
    flushN = 0;
  };

  size_t windowBase = 0;     // chunkBuf_ 第 0 字节对应的文件绝对偏移
  size_t windowLen  = firstRead;  // chunkBuf_ 中有效字节数
  size_t pos = 0;            // 当前解析游标(相对 windowBase)
  // [2026-11-28 跨页段落续行缩进误判修复] "pos==0 的窗口"首源行的段首标记(跨续读窗口传递):
  //   初始窗口=文件头 → 恒段首; 续读窗口在下方 else 分支捕获(memmove/续读会覆盖前一字节, 必须先取)。
  bool windowFirstLineIsParaStart = true;

  bool aborted = false;
  while (true) {
    std::vector<std::string> tempLines;
    size_t nextPos = pos;
    // [2026-11-28] 本轮排版调用首源行的段首判定:
    //   pos > 0 → 前一字节在窗口内(layoutPageFromBuffer 内部自检, 传什么都不看这里);
    //   pos == 0 → 沿用 windowFirstLineIsParaStart(文件头=段首 / 续读窗口=捕获值)。
    //   pos==0 且 windowBase>0 的两种来源: ① tail 起点本就是行首(前窗未完成行) → 捕获值已含
    //   真实判定; ② 整窗无换行的超长行行中段 → 捕获值恒 false(行中续点非段首)。
    bool callFirstIsPara = windowFirstLineIsParaStart;
    if (pos > 0) {
      callFirstIsPara =
          (sourceEncoding_ == encoding::Type::Utf16Le)
              ? (chunkBuf_[pos - 2] == '\n' && chunkBuf_[pos - 1] == '\0')
              : (sourceEncoding_ == encoding::Type::Utf16Be)
                    ? (chunkBuf_[pos - 2] == '\0' && chunkBuf_[pos - 1] == '\n')
                    : (chunkBuf_[pos - 1] == '\n');
    }
    // 作用: layoutPageFromBuffer(buf,len,absBase,fileSize,startPos,outLines,*nextPos,allowPartialFirstLine)
    //   -> bool: 从窗口 [absBase,absBase+len) 的 startPos 起排"一页", 返回是否成页(*nextPos=页末游标)。
    //   allowPartialFirstLine=false: 首行跨窗口边界时返回 false(交由续读补齐), 避免半行错分。
    bool laid = layoutPageFromBuffer(chunkBuf_.data(), windowLen, windowBase, fileSize, pos,
                                    tempLines, &nextPos, /*allowPartialFirstLine=*/false,
                                    /*allowInputSampling=*/false, /*outVisualLineSrc=*/nullptr,
                                    callFirstIsPara);
    // [2026-10-24 修复·超长行静默断流] 源文件存在 >=8193 字节无换行的超长"行"(实测《良陈美锦》txt
    //   前 ~272KB 为 GBK 正文, 之后接 ~2MB 二进制垃圾且内嵌 JPEG)时: 顺序窗口(8193B)永远装不下完整
    //   首行 -> 本函数恒返回 false 且 *nextPos 恒 = pos = 0 -> tail 涨满整个窗口 -> room=0 -> toRead=0
    //   -> 下方 break 静默退出, eof=0、页数停在断点(用户实测 227 页), 且全程无任何日志。
    //   降级: 窗口已满(windowLen>=CHUNK_SIZE)且游标未推进(pos==0)且未到 EOF 时, 改用
    //   allowPartialFirstLine=true 硬切(与 seek 路径 loadPageAtOffset 同款行为), 把超长行按窗口边界
    //   切成多"页", 构建得以继续推进直至真 EOF(eof=1, 总页数恢复正确)。
    //   注意条件必须含 pos==0: 窗口满但 pos>0 属"普通行跨越窗口边界", 应走下方续读补齐, 不可硬切。
    if (!laid && pos == 0 && windowLen >= CHUNK_SIZE && windowBase + windowLen < fileSize) {
      laid = layoutPageFromBuffer(chunkBuf_.data(), windowLen, windowBase, fileSize, pos,
                                  tempLines, &nextPos, /*allowPartialFirstLine=*/true,
                                  /*allowInputSampling=*/false, /*outVisualLineSrc=*/nullptr,
                                  callFirstIsPara);
    }
    if (laid) {
      const size_t pageStart = windowBase + nextPos;   // 下一页起点
      if (pageStart < fileSize) {
        // 攒入批写缓冲(不再 push_back 进 RAM 的整本 pageOffsets, 避免 32KB 连续块 OOM)。
        flushBuf[flushN++] = static_cast<uint32_t>(pageStart);
        ++builtCount;
        if (flushN == kStreamFlushCount) flushOffsets();
      }
      pos = nextPos;
      // [2026-11-28] 恰好消费到窗口尾: 下一窗口 pos==0, 其首源行段首标记 = 本游标前一字符
      //   (续读会覆盖 chunkBuf_, 必须现在取)。pos 恒 >0(首页至少消费一行); 到 EOF 时标记无人消费, 无害。
      if (pos >= windowLen) {
        windowFirstLineIsParaStart =
            (sourceEncoding_ == encoding::Type::Utf16Le)
                ? (chunkBuf_[pos - 2] == '\n' && chunkBuf_[pos - 1] == '\0')
                : (sourceEncoding_ == encoding::Type::Utf16Be)
                      ? (chunkBuf_[pos - 2] == '\0' && chunkBuf_[pos - 1] == '\n')
                      : (chunkBuf_[pos - 1] == '\n');
      }
    } else {
      // 窗口耗尽或首行跨边界: 续读下一段(保留未消化尾部, 不丢弃)
      if (windowBase + windowLen >= fileSize) break;   // 真 EOF(窗口已覆盖文件尾且无内容)
      const size_t tail = windowLen - pos;             // 未消化字节(通常是半行)
      // [2026-11-28] 捕获续读窗口首源行的段首标记: tail 起点=pos(未完成行的行首,
      //   !laid 时 pos 必为行首或 0), 其前一字符就在窗口里; memmove 会覆盖前部, 必须先取。
      //   pos==0 = 整窗无换行的超长行行中段 → 续读窗口仍是行中(非段首)。
      windowFirstLineIsParaStart =
          (pos == 0) ? false
                     : ((sourceEncoding_ == encoding::Type::Utf16Le)
                            ? (chunkBuf_[pos - 2] == '\n' && chunkBuf_[pos - 1] == '\0')
                            : (sourceEncoding_ == encoding::Type::Utf16Be)
                                  ? (chunkBuf_[pos - 2] == '\0' && chunkBuf_[pos - 1] == '\n')
                                  : (chunkBuf_[pos - 1] == '\n'));
      if (tail > 0) memmove(chunkBuf_.data(), chunkBuf_.data() + pos, tail);
      windowBase += pos;
      const size_t room = chunkBuf_.size() - tail;
      const size_t toRead = std::min(CHUNK_SIZE, std::min(room, fileSize - (windowBase + tail)));
      if (toRead == 0) break;
      if (!txt->readContent(chunkBuf_.data() + tail, windowBase + tail, toRead)) {
        aborted = true;  // 仅标记中止, 不当 EOF(与 extendIndex 同款安全网)
        break;
      }
      windowLen = tail + toRead;
      pos = 0;
      if (windowLen < chunkBuf_.size()) chunkBuf_[windowLen] = '\0';
      primeFontIfSd(reinterpret_cast<const char*>(chunkBuf_.data()) + tail, toRead);
    }

    // Yield to other tasks periodically(用 builtCount 计, 因已不再攒整本 vector)
    if (builtCount % 20 == 0) {
      vTaskDelay(1);
      // [2026-09-18 修正] 改用项目封装 resetTaskWatchdogIfSubscribed(): 仅当前任务已订阅 TWDT 才喂,
      //   未订阅时静默 no-op(不再刷 task not found)。
      resetTaskWatchdogIfSubscribed();
      // [2026-10-24 UAF 取证] 堆完整性哨兵: 打开《良陈美锦》(前 ~272KB GBK 正文 + ~2MB 二进制垃圾)首建
      //   索引 ~8s 后出现 LoadProhibited EXCVADDR=0xa5a5a5a9(0xA5=ESP-IDF 释放堆毒化值, 即 use-after-free
      //   指针) + IDLE0 栈金丝雀双 panic, 第一 panic 的应用帧被第二 panic 吞掉, 无法回溯。
      //   heap_caps_check_integrity_all(true) 遍历全部堆块(含 0xA5 毒化校验), 发现损坏时由 IDF 就地打印
      //   被踩块的地址/大小/归属——把第一现场在崩溃【前】抢救出来。构建期其余任务静止(render 任务在
      //   ulTaskNotifyTake 睡眠、TaskWorker 无任务), 校验无并发假阳性风险。
      //   作用: heap_caps_check_integrity_all(bool print) -> bool; true=堆完好, false=发现损坏(详情已打印)。
      if (!heap_caps_check_integrity_all(true)) {
        LOG_ERR("TRS", "HEAP CORRUPTION at page %u (fileOff=%zu) - abort index build to preserve scene",
                (unsigned)builtCount, windowBase + pos);
        aborted = true;  // 与 SD 读失败同款安全网: eof=0 部分索引落盘, 下次按需续建
        break;
      }
      // [2026-10-24 UAF 取证] loopTask 栈余量哨兵: loopTask 栈从堆分配, 建索引深链(排版→解码→SD 字体
      //   miss→bidi 整形)逼近 0 时溢出写穿相邻堆块——"堆对象被踩出 0xA5 毒指针"的候选根因之一。
      //   作用: uxTaskGetStackHighWaterMark(nullptr) -> UBaseType_t, 当前任务栈历史最小剩余(字)。
      const UBaseType_t loopHwm = uxTaskGetStackHighWaterMark(nullptr);
      if (loopHwm < 512) {
        LOG_ERR("TRS", "loopTask stack exhausted (HWM=%u words) at page %u - abort index build",
                (unsigned)loopHwm, (unsigned)builtCount);
        aborted = true;
        break;
      }
    }
  }

  flushOffsets();  // 写残余缓冲(无残留则 no-op)

  // 仅当真的排版到文件尾(window 覆盖 fileSize 且未因读失败中止)才算整本完成; 否则维持未完成态(eof=0),
  //   下次 render 由 ensurePageBuilt 继续续建(绝不污染 totalPages, 与 2026-10-23 修复一致)。
  const bool complete = (!aborted && (windowBase + windowLen >= fileSize));

  // 回补真实 count + eof 到头占位区(偏移 28 与 32); 单文件随机写, 仅重写首扇区, 不影响后续偏移。
  //   HalFile::write 按本机小端落盘, 与 writePod 字节序一致, loadPageIndexCache 的 readPod 可正确还原。
  const uint32_t finalCount = builtCount;
  const uint8_t  finalEof   = complete ? 1 : 0;
  f.seekSet(kHdrCountOffset);
  f.write(&finalCount, sizeof(finalCount));
  f.seekSet(kHdrEofOffset);
  f.write(&finalEof, sizeof(finalEof));
  f.close();

  // 构建结束后(堆已恢复)把整本索引读回 pageOffsets 供 render 使用; eofReached_/totalPages 由该函数据
  //   落盘 eof 标志回填(complete 时 eof=1 → totalPages=精确页数; 否则 eof=0 → 维持估算态)。
  const bool loaded = loadPageIndexCache();
  if (!loaded) {
    // 读回失败(极少见, 如 SD 瞬时错误/堆闸门 bail): 维持 pageOffsets=[0] 退化态, render 走
    //   ensurePageBuilt 续建。注意必须恢复 [0] 起点 —— loadPageIndexCache bail 时已把 vector 清空,
    //   空 vector 上 ensurePageBuilt 的 pageOffsets.back() 是未定义行为。
    LOG_ERR("TRS", "buildIndexStreaming: post-build reload failed; offsets unavailable, partial-index fallback");
    eofReached_ = false;
    pageOffsets.clear();
    pageOffsets.push_back(0);  // 恢复退化态起点(首页偏移 0)
  } else if (aborted) {
    LOG_INF("TRS", "buildIndexStreaming aborted by read failure; partial cache written (eof=0), totalPages kept at estimate");
  }
  LOG_DBG("TRS", "Built page index (streaming): %u pages (eof=%d)", (unsigned)pageOffsets.size(), (int)eofReached_);
}

void TxtReaderActivity::render(RenderLock&&) {
  if (!txt) {
    return;
  }

  // [2026-10-27 v10 页首收割] 切页渲染的第一件事: 清掉所有已满 2s 宽限期的墓碑, 把上一页
  //   遗留的可回收内存先还给堆, 再进入 prewarm/正文装载(它们要向 largest 伸手)。
  //   注意宽限期约束(kFontTombGraceMs=2s): 只能收"已过期"的; 本页翻页过程新产生的
  //   (如 mini 真拆建的 deferred free)仍要等 2s, 由原有 5 个收割点兜住。
  //   只在实际释放了内存时打 log, 避免每页刷屏。
  {
    const uint32_t freeBefore = ESP.getFreeHeap();
    SdCardFont::reapTombstonesNow();
    const uint32_t freeAfter = ESP.getFreeHeap();
    if (freeAfter > freeBefore) {
      LOG_DBG("TRS", "page-start reap: +%uB (free %u -> %u, largest=%u)",
              (unsigned)(freeAfter - freeBefore), (unsigned)freeBefore, (unsigned)freeAfter,
              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
  }

  // Initialize reader if not done
  if (!initialized) {
    initializeReader();
  }

  // [2026-09-14 WDT 修复·方案A] 懒重建(方向/行距/字号变更)进行中: 索引尚未覆盖目标页, 正文不可渲染。
  //   [2026-11-27 v2 书页快照版式] 撤回 2026-11-25 的"stale 页 + 轻量 toast"方案, 恢复整页
  //   "正在索引"界面并重设计(drawIndexingUi): 全部文本用阅读器当前字体(不再 3× 放大 UI 字库),
  //   中部正文书页预览(loop 任务节流重绘时采样) + 底部进度条 + "退出"提示条(可点中断)。
  //   当时弃用整页界面的两个顾虑均已解: ①静态画面像死机 → 8s/10% 双触发重绘 + 实时页数/预览
  //   滚动; ②返回不能卡住 → Back 在 loop 顶部先于本态处理, 另画"退出"提示条放行点击合成。
  //   锚定态维持"正文即画面、后台静默补建"(锚定的意义就是不遮挡阅读), 不受影响。
  if (rebuildPending_) {
    if (currentPage < 0) currentPage = 0;  // 分支位于下方 bounds check 之前, 保险钳制(状态栏画页码)
    renderer.clearScreen();
    if (anchorReading_) {
      // [2026-11-27 锚定阅读·方案A] 锚定态: 画锚点链当前页正文(内容位置精确, 页号粗估算),
      //   不再叠 "正在索引" 遮罩 —— 锚定的意义就是"换字体/开书瞬间回到原位置继续读",
      //   后台索引补建对用户透明(页号在吸附完成时自动校正)。
      //   [2026-11-27 方案C] 链首"上一页"改现场反排(renderAnchorPage 消化段), 无界面特例。
      renderAnchorPage();
      // [2026-11-27 锚定期菜单/书签放行] 锚定态也会产生 toast(长按加书签提示等),
      //   叠加绘制(正常路径的同款逻辑搬到协作态分支, 否则提示永远不可见)。
      if (toastUntilMs_ != 0) {
        if (toastIndexStyle_) {
          GUI.drawIndexingPopup(renderer, tr(STR_INDEXING), toastMsg_.c_str(), /*refresh=*/false);
        } else {
          GUI.drawPopup(renderer, toastMsg_.c_str());
        }
      }
    } else {
      // [2026-11-27 v2 书页快照版式] 整页"正在索引"界面: 全部文本用阅读器当前字体/字号,
      //   中部画正在建那页开头几行(loop 任务节流重绘时采样), 底部进度条 + 耗时提示;
      //   叠"退出"提示条(可点, suppressesHintBarTaps() 放行) —— 索引期间随时可中断返回。
      drawIndexingUi();
    }
    return;
  }

  // [2026-10-26 驻留] indexOnSd_ 时 pageOffsets 恒空(偏移表在 SD), 不能用 empty 判空文件。
  if (pageOffsets.empty() && !indexOnSd_) {
    renderer.clearScreen();
    renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_EMPTY_FILE), true, EpdFontFamily::BOLD);
    renderer.displayBuffer();
    return;
  }

  // Bounds check: 构建期间 totalPages 为估算值, 不能用它钳制 currentPage(否则恢复进度/跳页会被错截);
  // 仅精确构建(eofReached_)后才用 totalPages 钳制。
  if (currentPage < 0) currentPage = 0;
  if (eofReached_ && currentPage >= totalPages) currentPage = totalPages - 1;

  // [2026-09-18 修复②] 打开/恢复进度落在远页(currentPage 远超已建索引)时, 原 ensurePageBuilt(currentPage)
  //   在此【同步】把索引从首页一路建到 currentPage —— 1499 页大书可达分钟级, 阻塞 render 任务 + 同核饿死
  //   loopTask → 表现为"打开即卡死"(此前 TWDT 崩溃即同一慢操作被打断, 喂狗修复后转为纯卡死)。
  //   改为: 未覆盖则进入【分帧协作态】(复用 requestJumpToPage / extendIndexToJumpTarget 机制), 画
  //   "Indexing..." 弹窗, 由 loop() 按 20ms 预算增量构建, 完成后 requestUpdate() 重绘目标页 —— 与菜单/
  //   书签跳转同款体验, 设备全程响应(可 Back 退出), 不再冻结。
  // [2026-10-26 驻留] 覆盖判断改走 isPageIndexReady(驻留态 pageOffsets 恒空, size<=currentPage 恒真
  //   会让每帧 render 都进 requestJumpToPage → 内部 requestUpdate → 无限重绘循环)。
  if (!isPageIndexReady(currentPage)) {
    // [2026-11-27 锚定阅读·方案A] 进度页超出索引覆盖 + progress.bin v2 带有效字节偏移 → 锚定快开:
    //   不等索引建到该页(大书分钟级), 立即用偏移直渲正文(内容位置精确, 页号粗估算), 置
    //   rebuildPending_ 让 loop() 的 extendIndexToAnchor 后台分帧补建(建到锚点即停), 完成后
    //   吸附精确页号。无有效偏移(旧 4 字节进度文件 / GO_TO 跳页) → 沿用既有协作构建(等索引)。
    if (!anchorReading_ && resumeOffsetValid_) {
      enterAnchorReading(resumeOffset_);  // 消耗 resumeOffsetValid_, 建立锚点链 + 粗页号
      rebuildAnchorOffset_ = resumeOffset_;
      rebuildPending_ = true;             // loop() 接管后台补建(本帧先画锚点正文给用户看)
      jumpTargetPage_ = -1;               // 走 extendIndexToAnchor 路径(建到锚点偏移即停, 必覆盖)
      lastIndexingProgressTenth_ = 0;
      prefetchValid_ = false;             // 锚定期间页号语义漂移, 陈旧预载作废
      prefetchForPage_ = -1;
      renderer.clearScreen();
      renderAnchorPage();
      return;
    }
    requestJumpToPage(currentPage);  // 协作: 置 rebuildPending_=true + jumpTargetPage_=currentPage; 已覆盖则仅定位(不置 rebuildPending_)
    if (rebuildPending_) {  // 确实进入了分帧协作(未覆盖): 画整页索引界面返回, 等 loop() 增量构建
      // [2026-11-27 v2 书页快照版式] 同上分支: 书页预览 + 进度条 + "退出"提示条(可点中断)。
      renderer.clearScreen();
      drawIndexingUi();
      return;
    }
    // 已覆盖(极少见: 调用瞬间被并发覆盖): 落到下方正常渲染
  }

  // 索引已覆盖 currentPage: ensurePageBuilt 立即返回(no-op), 安全进入正文渲染。
  ensurePageBuilt(currentPage);
  if (eofReached_ && currentPage >= totalPages) currentPage = totalPages - 1;  // 精确构建后重新钳制

  // Load current page content
  // [翻页预取 2026-10-21] 命中上次空闲期预载的下一页正文 → 直接换缓冲, 关键路径上不再有
  //   loadPageAtOffset 的 SD 读+排版(实测数百 ms、随页内容浮动, 是"按键→画面可见"的最大软段)。
  //   未命中(反向翻页/跳页/首翻/预取失败)回落原同步加载, 行为零差异。
  // [预取竞态修复 2026-10-21] displayedPage 必须在装载前【快照】: loopTask 的翻页 currentPage++ 可在
  //   本 render 管线中段(sync load/DU BUSY 411ms/预取)任意时刻发生, 尾部再读 currentPage 会用过冲后
  //   的页号做 HIT 判断和预取目标(实测 10-21 log: 22/27 次 render stale —— 预取目标过冲一页, 命中率
  //   仅 19%)。快照后 HIT 判断/预取基准全部用 displayedPage, 与 loopTask 的递增彻底解耦。
  const int displayedPage = currentPage;  // 本次 render 实际显示的页(内容装载此刻的页号快照)
  // [2026-10-26 驻留] 统一取页起点: RAM 模式直取 vector; 驻留模式 O(1) seek index.bin 直读 4B。
  //   失败(SD 瞬时错误)仅记日志并放弃本帧 —— 屏幕尚未 clearScreen, 保留上一画面, 下次 render 重试。
  size_t offset = 0;
  if (!pageOffsetAt(displayedPage, offset)) {
    LOG_ERR("TRS", "render p%d: pageOffsetAt failed (resident=%d), skip frame", displayedPage, (int)indexOnSd_);
    // [2026-10-27 墓碑饿死修复] 跳帧 = 本帧不排版不查字形 → 所有原收割点都不会被调到。
    //   SD 故障期僵尸墓碑(~25KB)无人释放 → 堆钉死 → SD 继续失败 → 继续跳帧(死锁,
    //   p122~p126 连续 5 页 skip frame 实证)。跳帧路径主动收割, 斩断死锁环。
    SdCardFont::reapTombstonesNow();
    // [2026-10-27 v9 skip-frame 自动重渲染] 跳帧时页码已 ++ 但屏幕未动 → 用户再按一次
    //   会"视觉跳两页"(2026-10-27 log: p1015/p1016 连续 skip 后第三次按键才见 p1017)。
    //   这里安排 loop() 在 500ms 后重渲染同一页; SD 故障窗口(实测 3~4s)内自动补帧,
    //   8 次上限 ≈ 4s 后放弃(等下一次按键), 不无限刷 SD。渲染成功路径在下方清零计数。
    if (pageOffsetRetryCount_ < 8) {
      pageOffsetRetryPending_ = true;
      pageOffsetRetryAtMs_ = millis() + 500;
    }
    return;
  }
  // 页起点读取成功 → 任何未完成的同页重渲染都不再需要(本帧就是成功帧)
  pageOffsetRetryPending_ = false;
  pageOffsetRetryCount_ = 0;
  size_t nextOffset;
  uint32_t preloadStartMs = millis();
  // [2026-11-05 诊断·两页相同取证] 快照进入本帧时的预载状态(HIT 判定依据), 供 [FP] 日志对拍:
  //   pfBefore=1/N 时若走 HIT —— 换入内容的 fp 应等于 doPrefetchNextPage 打印的 prefetch pN fp;
  //   若 HIT 后 fp 反而等于上一页, 即"预载内容与页号错配"(预载内容错页)的直接证据。
  const bool pfValidBefore = prefetchValid_;
  const int pfPageBefore = prefetchForPage_;
  bool prefetchHit = false;
  if (prefetchValid_ && prefetchForPage_ == displayedPage) {
    prefetchHit = true;
    currentPageLines.swap(prefetchLines_);   // O(1) 指针交换, 零拷贝
    // [2026-11-28 跨页段落续行缩进修复] 正文缓冲 swap 时"首行是否段中续行"标记一并交接
    //   (两成员永远与各自正文缓冲同生共死, 见 .h 注释)。
    curPageStartsMidPara_ = prefetchStartsMidPara_;
    prefetchValid_ = false;
    prefetchForPage_ = -1;
    // [2026-10-30] 交换后 prefetchLines_ 持有【上一页】正文(被换出的旧 currentPageLines);
    //   本帧显示的是 displayedPage, 该旧页正文既非当前页也非下一页预取目标(下一页由 render 末尾
    //   doPrefetchNextPage 另行装载 N+2), 纯属 prewarm 窗口里的占坑内存。立刻 clear 归还堆,
    //   减少碎片、抬高 largest 连续块, 让下方 renderPage 的字体 prewarm(要连续块)更容易要到内存。
    prefetchLines_.clear();
    LOG_DBG("TRS", "render p%d: prefetch HIT (saved ~preload ms)", displayedPage);
  } else {
    currentPageLines.clear();
    // [2026-11-28 跨页段落续行缩进修复] 出参带回"首行是否段中续行", 供 renderPage 首行缩进判定。
    loadPageAtOffset(offset, currentPageLines, nextOffset, /*allowInputSampling=*/false,
                     &curPageStartsMidPara_);
    // [2026-10-30] stale/无预取: 旧预取正文(prefetchLines_)对当前页无用, 且当前页已从 SD 重读进
    //   currentPageLines。立刻释放旧预取, 给下方字体 prewarm 腾连续块(否则这块占坑内存要等到 render
    //   末尾 doPrefetchNextPage 才清, 晚于 prewarm 窗口, 正是"字找不到"的帮凶)。
    prefetchLines_.clear();
    prefetchValid_ = false;
    prefetchForPage_ = -1;
    LOG_DBG("TRS", "render p%d: sync load %lu ms (prefetch %s)", displayedPage,
            (unsigned long)(millis() - preloadStartMs),
            prefetchValid_ ? "stale" : "none");
  }

  // [2026-11-05 诊断·两页相同取证] 本帧正文指纹 [FP]: 与上一帧对拍 ——
  //   页号推进但 fp 相同 = 内容错页; off 与上一帧相同 = 索引出现重复页起点(相邻页共用同一 offset);
  //   src=HIT 且 pfBefore=1/<本页> 但 fp 等于上一页 = 预载内容与 prefetchForPage_ 标号错配。
  {
    int fpLines = 0;
    const uint32_t fp = txtPageFingerprint(currentPageLines, &fpLines);
    LOG_INF("TRS", "[FP] render p%d off=%u src=%s lines=%d fp=%08lx pfBefore=%d/%d",
            displayedPage, (unsigned)offset, prefetchHit ? "HIT" : "sync", fpLines,
            (unsigned long)fp, (int)pfValidBefore, pfPageBefore);
  }

  renderer.clearScreen();
  renderPage(displayedPage);

  // Save progress
  saveProgress();

  // 临时提示(加书签/移除等)叠加在已绘制页面之上, 短暂显示后由 loop 清除。
  // [2026-10-26] indexStyle 提示(跳转守卫"索引建立中")改用"正在索引"大白卡:
  //   白底黑字 + 放大镜图标 + 加粗标题, 比黑底白字小 toast 醒目易读(用户反馈 toast 看不清)。
  if (toastUntilMs_ != 0) {
    if (toastIndexStyle_) {
      GUI.drawIndexingPopup(renderer, tr(STR_INDEXING), toastMsg_.c_str(), /*refresh=*/false);
    } else {
      GUI.drawPopup(renderer, toastMsg_.c_str());
    }
    renderer.displayBuffer();
  }

  // [2026-10-27 撤回后台索引] 不再在 render 末尾后台补全整本索引: 索引仅按需构建 —— 正向翻页由
  //   loop() 的 ensurePageBuilt(currentPage+1) 续建下一页, 跳页/恢复远页由 requestJumpToPage 协作态建到目标页。
  //   空闲期仍用于方向性预取(载入 displayedPage+1 正文), 把 SD 读+排版从关键路径挪到此处。
  // [预取竞态修复 2026-10-21] 基准传 displayedPage(快照)而非尾部现读 currentPage, 防预取过冲一页(pN+2)致 stale。
  doPrefetchNextPage(displayedPage);
  // [2026-10-24 UAF 取证] render 管线出口哨兵(仅记日志): 覆盖 drawText(overflow ring)/预取(loadPageAtOffset
  //   → 排版→SD 字体)/后台补索引整条链, 若 0xa5a5a5a9 类 UAF 发生在渲染期, 此处把被踩块详情打印在崩溃前。
  //   与 loopTask 并发, 不持堆锁, 假阳性可能 → 只记录不中止。
  if (!heap_caps_check_integrity_all(true)) {
    LOG_ERR("TRS", "HEAP CORRUPTION after render pipeline p%d", displayedPage);
  }
}

void TxtReaderActivity::doPrefetchNextPage(int basePage) {
  // [预取竞态修复 2026-10-21] 入参 basePage = 调用方 render 实际显示的页(displayedPage 快照),
  //   不再尾部现读 currentPage —— 修"按键落在渲染管线中段 → 预取目标过冲 → 下一 render 必 stale"。
  //   唯一调用点在 render() 尾部, 传 displayedPage 快照。
  const int target = basePage + 1;
  // 幂等: 同一目标页已预载成功且仍有效 → 跳过(电池图标等触发 render 重进时不重复读 SD)。
  // 注意 basePage+1 渲染消费掉预载后 prefetchValid_ 已被置 false, 正常路径不会误跳过。
  if (prefetchValid_ && prefetchForPage_ == target) {
    // [2026-11-05 诊断·两页相同取证] 幂等跳过: 打印现有预载指纹 —— 若该 fp 等于 basePage 本帧
    //   [FP] 的 fp, 即"预载内容与页号错配"(下一次翻页 HIT 会显示上一页内容)的直接证据。
    int fpLines = 0;
    const uint32_t fp = txtPageFingerprint(prefetchLines_, &fpLines);
    LOG_INF("TRS", "[FP] prefetch p%d SKIP already-valid lines=%d fp=%08lx", target, fpLines,
            (unsigned long)fp);
    return;
  }
  prefetchValid_ = false;
  prefetchForPage_ = -1;
  if (!txt || rebuildPending_) return;              // 懒重建期间由 loop() 主导, 不抢
  ensurePageBuilt(target);                          // 索引未覆盖则现在建(原为按键现场同步建, 代价挪到空闲期)
  if (eofReached_ && target >= totalPages) return;  // 已是末页, 无下一页可预取
  // [2026-10-26 驻留] 覆盖判断改 isPageIndexReady(驻留态 pageOffsets 恒空, 旧判断会禁用预取)。
  if (!isPageIndexReady(target)) return;
  const uint32_t t0 = millis();
  size_t dummyNext;
  size_t targetOffset = 0;
  if (!pageOffsetAt(target, targetOffset)) return;  // 驻留直读失败 → 本轮放弃预取, 翻页回落同步加载
  prefetchLines_.clear();
  if (loadPageAtOffset(targetOffset, prefetchLines_, dummyNext, /*allowInputSampling=*/false,
                       &prefetchStartsMidPara_)) {
    prefetchForPage_ = target;
    prefetchValid_ = true;
    // [2026-11-05 诊断·两页相同取证] 预载指纹: 与后续 render p<target> 的 [FP] fp 对拍(应一致,
    //   不一致 = 预载内容装载后被他人改动); 与 basePage 的 fp 相同 = pageOffsetAt(target) 取到了
    //   与当前页相同的页起点(索引重复页起点, "下一页与当前页同文"的直接根因)。
    int fpLines = 0;
    const uint32_t fp = txtPageFingerprint(prefetchLines_, &fpLines);
    LOG_INF("TRS", "[FP] prefetch p%d off=%u lines=%d fp=%08lx (%lu ms)", target,
            (unsigned)targetOffset, fpLines, (unsigned long)fp, (unsigned long)(millis() - t0));
  } else {
    LOG_INF("TRS", "[FP] prefetch p%d load FAILED (off=%u)", target, (unsigned)targetOffset);
  }
}

void TxtReaderActivity::renderPage(int displayedPage) {
  const int lineAdvance = lineAdvancePx_;  // 已含行距压缩(紧/常/宽)的逐行步进
  const int contentWidth = viewportWidth;

  // [2026-11-25 v5·版式补齐] 词间距/字间距/段落缩进绘制参数(与 layoutPageFromBuffer 同源同口径)。
  const float wordScale = txtWordScale();
  const int letterSp = SETTINGS.effLetterSpacingPx();
  const int indentPx =
      (SETTINGS.effParaIndentChars() > 0)
          ? SETTINGS.effParaIndentChars() * renderer.getTextAdvanceX(cachedFontId, "\xe6\xad\xa3",  // "正"
                                                                EpdFontFamily::REGULAR)
          : 0;
  // 词间距/字间距生效时走逐字绘制; RTL 行(Bidi 视觉序)与逐字绘制不兼容, 退回整行路径。
  // [2026-11-28 专注阅读接入 TXT] 开启后含英文词的行也要走逐字路径(前缀伪粗体, 见 renderLines 内
  //   lineFocus 注释), 故这里把焦点开关纳入"是否可能逐字"的粗判定; 逐行的精确判定在 renderLines。
  const bool focusOn = SETTINGS.effFocusReading() != 0;
  const bool adjustedDraw = (wordScale != 1.0f || letterSp > 0 || focusOn);

  // Render text lines with alignment
  auto renderLines = [&]() {
    int y = cachedOrientedMarginTop;
    const size_t lineCount = currentPageLines.size();
    for (size_t li = 0; li < lineCount; ++li) {
      const auto& line = currentPageLines[li];
      if (!line.empty()) {
        // [v5] 段落首行缩进: 页首行 / 空行后的行 且行首无自带空白 → x 起点右移 indentPx,
        //   对齐/标点尾随的可用宽同步收窄(与断行测宽的 availWidth 同一规则)。
        //   [2026-11-28 跨页段落续行缩进误判修复] 页首行(li==0)还要看 curPageStartsMidPara_:
        //   跨页长段落的续页首行是上一页折过来的段中续行, 不加缩进(loadPageAtOffset 读页起点
        //   前一字符判定, 预载 HIT 路径经 swap 交接, 见 .h 注释) —— 否则段中续行被误缩进,
        //   且缩进收窄可用宽还会改变折行点(分页跟着偏)。
        const bool paraFirst = ((li == 0 && !curPageStartsMidPara_) ||
                                (li > 0 && currentPageLines[li - 1].empty()));
        const int indentX =
            (paraFirst && !txtHasLeadingWhitespace(line)) ? indentPx : 0;
        const int availW = contentWidth - indentX;
        int x = cachedOrientedMarginLeft + indentX;
        const bool lineIsRtl = BidiUtils::startsWithRtl(line.c_str(), BidiUtils::RTL_PARAGRAPH_PROBE_DEPTH);
        // [2026-11-28 专注阅读接入 TXT·用户指令"TXT 也实现专注阅读"] 每行精确判定是否走逐字路径:
        //   ① 词间距/字间距生效(adjustedDraw); ② 专注阅读生效 且 本行非 RTL 且 行内有英文词。
        //   专注阅读的实现: 每个英文词前 45% 字符(钳 1..9, EPUB 引擎同规则)画【伪粗体】——
        //   同字形在 x+1 处重画一遍加粗笔画。为什么不用真 BOLD: SD 阅读字体(单 style)请求
        //   BOLD 会被 SdCardFont 样式回退表静默换成 REGULAR(SdCardFont.cpp:2264), 真粗体
        //   根本画不出来; 伪粗体是单字重字体下唯一可见方案。字宽仍按 REGULAR 测量, 与断行
        //   口径一致, 不破分页。纯 CJK 行/RTL 行 lineFocus 恒 false → 原路径零开销。
        //   优先级: 专注阅读行走逐字路径 → "标点后留空格"路径让位(二者互斥, 焦点优先)。
        const bool lineFocus = focusOn && !lineIsRtl && txtLineHasLatinWord(line.c_str());
        const bool perCharDraw = (adjustedDraw || lineFocus) && !lineIsRtl;
        uint8_t effectiveAlignment = cachedParagraphAlignment;
        if (lineIsRtl && (effectiveAlignment == CrossPointSettings::LEFT_ALIGN ||
                          effectiveAlignment == CrossPointSettings::JUSTIFIED)) {
          effectiveAlignment = CrossPointSettings::RIGHT_ALIGN;
        }
        // [2026-11-27] adjustedDraw 时顺带回传字符数(供下方 JUSTIFIED 均摊算间隙数)。
        //   [2026-11-28 专注阅读] perCharDraw(含 lineFocus)时同样走逐字测量口径。
        int lineChars = 0;
        const int textWidth = perCharDraw
                                  ? txtMeasuredLineWidth(renderer, cachedFontId, line.c_str(), wordScale, letterSp,
                                                         &lineChars)
                                  : renderer.getTextAdvanceX(cachedFontId, line.c_str(), EpdFontFamily::REGULAR);

        // [2026-10-28 标点后留固定空格·v3] 推翻今晨"字间隙·撑满全屏": 用户要求宽度上不要撑满、
        //   文字之间不要加间隙, 只在【自然宽度】下给【标点符号之后】追加一个固定空格。
        //   规则:
        //     - 仅 SD 字体 + LEFT/JUSTIFIED 生效; CENTER/RIGHT(含 RTL 行)/非 SD 字体走原对齐。
        //     - punctTrail = 平均字形宽 / 4(四分之一身, 温和); 在每个标点后追加该空隙(分段绘制)。
        //     - 汉字之间零额外空隙(完全符合"文字之间不要加空格")。
        //     - 仅当整行加入尾随空隙后总宽仍 < 内容宽时才落空隙; 否则该行自然宽度原样绘制, 防溢出右边界。
        //   整行总宽 = textWidth + 标点数×punctTrail, 不再刻意填满, 行尾留白即自然留白。
        const bool sdSpread = renderer.isSdCardFont(cachedFontId);
        bool addPunctTrail = false;
        int punctTrail = 0;
        // [2026-11-28 专注阅读] 门槛从 adjustedDraw 改 perCharDraw: 焦点行走逐字路径, 标点尾随空格让位。
        if (!perCharDraw && sdSpread &&
            (effectiveAlignment == CrossPointSettings::LEFT_ALIGN ||
             effectiveAlignment == CrossPointSettings::JUSTIFIED) &&
            textWidth < availW) {
          int nGlyph = 0;
          int nPunct = 0;
          const unsigned char* cpPtr = reinterpret_cast<const unsigned char*>(line.c_str());
          uint32_t cp;
          while ((cp = utf8NextCodepoint(&cpPtr)) != 0) {
            ++nGlyph;                                   // 作用: 统计全行码点数(算平均字形宽)
            if (txtIsPunct(cp)) ++nPunct;               // 作用: 统计标点数 = 尾随空格位置数
          }
          if (nPunct > 0 && nGlyph > 0) {
            const int avgGlyph = textWidth / nGlyph;    // 平均字形宽(像素)
            punctTrail = avgGlyph / 4;                  // 四分之一身: 温和的标点后尾随空格
            if (punctTrail > 0 && textWidth + nPunct * punctTrail <= availW) {
              addPunctTrail = true;
            }
          }
        }

        if (addPunctTrail) {
          // 分段绘制: 累积码点到"标点"为止整段照常 drawText, 然后 x 前进"段宽 + punctTrail"。
          //   每段仍走 drawText 完整链路(Bidi 视觉序/连字/kern), 段内排版与整行一致;
          //   空隙只落在标点之后, 汉字之间零额外空隙。行尾若是标点则末次前进为尾随空格(无字形, 无害)。
          std::string run;
          const unsigned char* cpPtr = reinterpret_cast<const unsigned char*>(line.c_str());
          uint32_t cp;
          while ((cp = utf8NextCodepoint(&cpPtr)) != 0) {
            utf8AppendCodepoint(cp, run);  // 作用: 把码点按 UTF-8 追加进当前段
            if (txtIsPunct(cp)) {
              renderer.drawText(cachedFontId, x, y, run.c_str(), true, EpdFontFamily::REGULAR,
                                BidiUtils::BidiBaseDir::AUTO);
              // 作用: getTextAdvanceX 返回该段字符串的自然渲染宽度(像素), 供下一段起点定位
              x += renderer.getTextAdvanceX(cachedFontId, run.c_str(), EpdFontFamily::REGULAR) + punctTrail;
              run.clear();
            }
          }
          if (!run.empty()) {
            renderer.drawText(cachedFontId, x, y, run.c_str(), true, EpdFontFamily::REGULAR,
                              BidiUtils::BidiBaseDir::AUTO);
          }
        } else if (perCharDraw) {
          // [2026-11-25 v5·版式补齐] 词间距/字间距逐字绘制: 每字单独 drawText, x 推进 =
          //   修正字宽(空格 × wordScale) + 字间距 letterSp —— 与断行测宽贪心循环完全同口径,
          //   行尾不多不少。RTL 行不走此路径(Bidi 视觉序会被逐字打乱), 退回整行绘制。
          //   [2026-11-28 专注阅读] lineFocus 的行也走本路径: 每个英文词前 45% 字符(钳 1..9,
          //   EPUB 同规则)在 x+1 处重画一遍 = 伪粗体(SD 单字重字体无真粗体, 见 lineFocus 注释);
          //   重画不改 x 步进(字宽仍按 REGULAR 测量口径), 断行/分页/对齐均不受影响。
          // [2026-11-27 字间距"整页左靠"修复·均摊两端对齐] 根因: 贪心断行下每行收尾剩余
          //   = 可用宽 mod 字位(字宽+letterSp)。字间距 0 时余数 <1 字宽肉眼无感; 字间距 4
          //   把字位撑大后, 余数涨到接近整字宽(真机实测 ~31px/行, 且每行都一样) → 整页
          //   统一往左缩、右边留白显著大于左边。修复: JUSTIFIED(默认对齐)且字间距>0 时,
          //   把行尾剩余均摊进行内字间隙(每间隙多 spreadExtra px), 行尾补齐到右边距。
          //   【只改绘制步进, 不改断行】分页/索引/进度/反排全部不受影响。
          //   约束: ① 段末视觉行(下一视觉行为空行/本页最后一行)不均摊, 保持自然收尾
          //           (与排版侧"段首判定"同一镜像规则, 跨页段落续页首行接受误判瑕疵);
          //         ② spreadExtra 钳制 ≤ letterSp —— Latin 断词等短非段末行剩余大, 不钳
          //           会把行拉得稀稀拉拉; 宁可少均摊留白, 不做怪异拉伸。
          int spreadExtra = 0;
          if (effectiveAlignment == CrossPointSettings::JUSTIFIED && letterSp > 0 && lineChars > 1) {
            const bool paraLast = (li + 1 >= lineCount) || currentPageLines[li + 1].empty();
            if (!paraLast) {
              const int leftover = availW - textWidth;  // 行尾剩余 = 可用宽 - 可见行宽(不含末字后间距)
              if (leftover > 0) {
                spreadExtra = leftover / (lineChars - 1);  // 间隙数 = 字符数-1; 整除零头留在行尾(≤n px, 不可见)
                if (spreadExtra > letterSp) spreadExtra = letterSp;
              }
            }
          }
          // [2026-11-27 顺手补] 逐字路径此前完全忽略 CENTER/RIGHT 对齐(恒从左边距画起)。
          //   用 textWidth(可见行宽, 含字间隙)算 x 起点, 与整行路径同一公式。
          if (effectiveAlignment == CrossPointSettings::CENTER_ALIGN) {
            x = cachedOrientedMarginLeft + indentX + (availW - textWidth) / 2;
          } else if (effectiveAlignment == CrossPointSettings::RIGHT_ALIGN) {
            x = cachedOrientedMarginLeft + indentX + availW - textWidth;
          }
          size_t p = 0;
          // [2026-11-28 专注阅读] 当前词剩余"伪粗体"字符数(0=普通)。词首时按词字母总数重算。
          int boldLeft = 0;
          while (p < line.size()) {
            const unsigned char c = static_cast<unsigned char>(line[p]);
            const size_t cl = (c < 0x80) ? 1 : (c < 0xE0) ? 2 : (c < 0xF0) ? 3 : 4;
            const size_t adv = (p + cl <= line.size()) ? cl : (line.size() - p);
            char one[5] = {0};
            memcpy(one, line.c_str() + p, adv);
            const int cw0 = renderer.getTextAdvanceX(cachedFontId, one, EpdFontFamily::REGULAR);
            const int cw = (c == ' ' && adv == 1) ? static_cast<int>(static_cast<float>(cw0) * wordScale) : cw0;
            // 词首判定: 本字节是 ASCII 字母 且 前一字节不是(字母恒单字节, 字节级判定安全;
            //   前一字节若属于多字节 CJK 序列, 其值 ≥0x80, 不会误判成字母)。
            //   词首处向前扫描词字母总数 → 前缀粗体数 = 字母数×45%(钳 1..9, EPUB 同规则)。
            if (txtIsAsciiLetter(c)) {
              const bool prevIsLetter =
                  (p > 0) && txtIsAsciiLetter(static_cast<unsigned char>(line[p - 1]));
              if (!prevIsLetter) {
                size_t q = p;
                while (q < line.size() && txtIsAsciiLetter(static_cast<unsigned char>(line[q]))) q++;
                int nBold = static_cast<int>((q - p) * 45 / 100);
                if (nBold < 1) nBold = 1;
                if (nBold > 9) nBold = 9;
                boldLeft = nBold;
              }
            } else {
              boldLeft = 0;  // 词结束(空格/标点/CJK): 复位(防御, 正常流 boldLeft 到词尾已自减为 0)
            }
            renderer.drawText(cachedFontId, x, y, one, true, EpdFontFamily::REGULAR,
                              BidiUtils::BidiBaseDir::AUTO);
            if (boldLeft > 0) {
              // 伪粗体: 同字形 x+1 重画一遍(竖笔画加粗, e-ink 黑叠黑无副作用); 不改步进宽度。
              renderer.drawText(cachedFontId, x + 1, y, one, true, EpdFontFamily::REGULAR,
                                BidiUtils::BidiBaseDir::AUTO);
              boldLeft--;
            }
            x += cw + letterSp + spreadExtra;  // [2026-11-27] 均摊: 每字位多走 spreadExtra
            p += adv;
          }
        } else {
          // Apply text alignment (original)
          switch (effectiveAlignment) {
            case CrossPointSettings::LEFT_ALIGN:
            default:
              // x already set to left margin
              break;
            case CrossPointSettings::CENTER_ALIGN: {
              x = cachedOrientedMarginLeft + indentX + (availW - textWidth) / 2;
              break;
            }
            case CrossPointSettings::RIGHT_ALIGN: {
              x = cachedOrientedMarginLeft + indentX + availW - textWidth;
              break;
            }
            case CrossPointSettings::JUSTIFIED:
              // For plain text, justified is treated as left-aligned
              // (true justification would require word spacing adjustments)
              break;
          }

          renderer.drawText(cachedFontId, x, y, line.c_str(), true, EpdFontFamily::REGULAR,
                            BidiUtils::BidiBaseDir::AUTO);
        }
      }
      y += lineAdvance;
    }
  };

  // Font prewarm: scan pass accumulates text, then prewarm, then real render
  // [2026-10-27 翻案·重接保活(方案A-v2)] 旧回滚记录(见 git 史): keepForNextPage 在 mini 预算
  //   4~8KB 年代实测无收益(命中率≈0)且谷底更低。现前提已变, 重接 keep 模式重测:
  //   ① 预算上限 16KB(v2·精确制), 一页覆盖 75/126 字, 高频字跨页必命中(中文 Zipf: 前 100 字
  //     覆盖 ~50% 语料), 命中率不再≈0;
  //   ② v8 overflow 槽内缓冲复用: 保活的 32 槽位图不再产生每页 new/free, 常驻零搅动;
  //   ③ 非保活(每页清场)已被本日 log 实证有害: 每页 dtor/ctor clearCache 制造 ~27KB 僵尸墓碑
  //     (mini 16K + overflow 位图), 连续快翻(<2s/页)时未满宽限收不掉 → free 63→13K 塌陷 →
  //     largest 6.9K → SD 失败风暴(p1→p2 实测); 慢翻虽能靠页首收割兜住, 但快翻必复发。
  //   验证口径: MEM 谷底不再塌到 <20K; 快速连翻无 "failed to seek to bitmap" 风暴;
  //   prewarmCache(SD) not-found 数显著下降(子集命中生效)。若谷底反而恶化则再次回滚。
  auto* fcm = renderer.getFontCacheManager();
  auto scope = fcm->createPrewarmScope(/*keepForNextPage=*/true);
  renderLines();  // scan pass — text accumulated, no drawing
  scope.endScanAndPrewarm();

  // BW rendering
  renderLines();
  renderStatusBar(displayedPage);

  // [2026-11-07 全局深色模式] 原"深色模式(阅读反色)"内容层整帧取反分支已删除;
  //   开机恒定深色也已撤销(用户指令"将默认深色模式的逻辑去掉", main.cpp 不再 setInverted)。
  //   此处若再 invertScreen 会与 facade 层反色叠加成双重反色(变回白底)。
  //   TXT 菜单"深色"项 = 纯运行时反色开关(见下方 DARK action, 直接切 display.setInverted,
  //   不落盘, 重启回白底)。[2026-11-23 用户指令"深色只影响阅读页"] 反色状态限定在阅读会话内
  //   (onEnter 强制白底 / onExit 强制恢复), 其它界面永不被反色。

  // [2026-10-27] 普通翻页走 baseless 降级分支恒为白刷(v2.4, 用户认可); 周期全刷(每
  //   SETTINGS.getRefreshFrequency() 页, 计数器见下方 displayWithRefreshCycle)走黑闪全清:
  //   forceFullClearNext → _forceGcNext → baseless 降级分支跳过白刷 → LUT_GC 黑闪重新饱和黑字/清残影。
  //   whiteFullRefresh=false(2026-10-26 曾为 true=纯白刷, 现按用户要求改回黑闪周期全刷)。
  ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh, /*async=*/false, /*whiteFullRefresh=*/false);

  if (SETTINGS.textAntiAliasing) {
    ReaderUtils::renderAntiAliased(renderer, [&renderLines]() { renderLines(); });
  }
  // scope destructor clears font cache via FontCacheManager
}

void TxtReaderActivity::renderStatusBar(int displayedPage) const {
  // [2026-10-23 修复 Q9] 状态栏页号必须用 render() 起始处的 displayedPage 快照, 与正文一致;
  //   原代码此处读实时 currentPage, 若翻页键落在 render 管线的 SD 读/排版窗口内(currentPage 已 +1),
  //   会出现"正文停在 N、状态栏却显示 N+1"的错位。现在正文与状态栏共用同一快照页号。
  const float progress = totalPages > 0 ? (displayedPage + 1) * 100.0f / totalPages : 0;
  // [2026-11-23 用户指令·阅读页状态栏三段式] 中部显示书名(TXT 无章节概念, 书名即标题; 不再受
  //   showsTitle 设置门控, 与 EPUB 恒显章节名对齐), 左=电池+百分比, 右=页码; textYOffset=10
  //   页码离屏底 +10px(与 EPUB 同步)。
  std::string title = txt->getTitle();
  // 索引未到 EOF 时 totalPages 为估算值 → 传 pageCountEstimated=true, 页码显示 "~N+";
  // eofReached_ 后为精确值, "~" 自动消失。
  GUI.drawReaderStatusBar(renderer, progress, displayedPage + 1, totalPages, title, /*textYOffset=*/10,
                          /*isPageBookmarked=*/false, /*pageCountEstimated=*/!eofReached_);
}

bool TxtReaderActivity::saveProgress() const {
  // [2026-10-27] 索引未完成时不记录该页为恢复页: 仅当索引已覆盖 currentPage(isPageIndexReady)
  //   才落盘进度, 否则保留上一次有效恢复页。避免把"索引尚未建好"的页记为下次恢复页 —— 否则重开时需从零
  //   重建到该页, 且可能落在不一致位置。远跳分帧构建期间 render 提前返回(不进本函数), 此处主要兜
  //   ensurePageBuilt 失败(低堆)等边界; 正常 render 路径 ensurePageBuilt 已先建好当前页, 故此守卫恒成立。
  // [2026-11-27 锚定] 锚定中索引必未覆盖粗页号, 但阅读偏移(锚点链)精确有效 → 守卫放宽为
  //   "索引已覆盖 或 锚定中", 偏移取链当前位置; 页号为粗值, 下次开书走锚定直渲后吸附校正。
  if (!isPageIndexReady(currentPage) && !anchorReading_) {
    return false;
  }
  // [2026-11-27 锚定阅读·progress v2] 8 字节: [page u16][rsv u16][offset u32 LE]。
  //   offset = 本页起点的字节偏移: 下次开书若进度页超出索引覆盖(索引只建了部分/被重建),
  //   直接用 offset 锚定渲染(内容位置精确), 不再"重排几百页等索引"(旧 4 字节只存页号,
  //   正是《三国演义》进度 774 > 缓存 523 每次开书卡索引数分钟的根因)。
  //   offset 取不到且不在锚定态时写 0xFFFFFFFF 无效标记, 退回旧行为。
  //   loadProgress 兼容读旧 4 字节文件(只读到页号, 无偏移)。
  size_t off = 0;
  bool offOk = false;
  if (anchorReading_ && !anchorChain_.empty()) {
    // [2026-11-27 响应性修复] 锚定期的链由【渲染任务】推进(渲染当前页时把 nextOffset 压链尾),
    //   读侧需与渲染任务串行(链是 vector, push_back 可能重分配 → 裸读是数据竞争)。
    //   但主循环【绝不能阻塞】等这把锁(渲染任务持锁排版 ~1.3s)→ 用 try_lock:
    //   拿不到就跳过本次落盘, 下一帧再试(进度落盘是尽力而为, 退出时还有 onExit 兜底)。
    std::unique_lock<std::recursive_mutex> lk(indexMutex_, std::try_to_lock);
    if (!lk.owns_lock()) {
      return false;
    }
    off = anchorChain_[anchorReadIdx_];
    offOk = true;
  } else {
    offOk = pageOffsetAt(currentPage, off);
  }
  const uint32_t offVal = offOk ? static_cast<uint32_t>(off) : 0xFFFFFFFFu;
  uint8_t data[8];
  data[0] = currentPage & 0xFF;
  data[1] = (currentPage >> 8) & 0xFF;
  data[2] = 0;
  data[3] = 0;
  data[4] = offVal & 0xFF;
  data[5] = (offVal >> 8) & 0xFF;
  data[6] = (offVal >> 16) & 0xFF;
  data[7] = (offVal >> 24) & 0xFF;
  if (!ProgressFile::writeAtomic(txt->getCachePath(), data, sizeof(data))) {
    LOG_ERR("TRS", "Failed to save progress: page %d off=%u", currentPage, (unsigned)offVal);
    return false;
  }
  // [2026-08-19] 同步已读进度百分比到最近阅读卡片。算法与 getScreenshotInfo() 一致:
  // 作用: 百分比 = (当前页+1) / 总页数 * 100; 仅在总页数已知(索引缓存已完整构建)时计算。
  if (totalPages > 0) {
    int pct = static_cast<int>((currentPage + 1) * 100.0f / totalPages + 0.5f);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    RECENT_BOOKS.setProgress(txt->getPath(), pct);
  }
  return true;
}

void TxtReaderActivity::saveProgressTo(int page) const {
  // [2026-10-27 跳转静默重启] 无条件把指定页写入 progress.bin: 跳转目标页索引尚未建好时,
  //   saveProgress() 的 isPageIndexReady 守卫会拒写, 致使"构建失败→静默重启回目标页"前无法落盘目标页;
  //   本函数绕过守卫直接写 page, 重启后 loadProgress() 读回 currentPage=page, render 重新进入协作态续建到该页。
  // [2026-11-27 锚定阅读·progress v2] 8 字节: [page u16][rsv u16][offset u32 LE]。锚定中写锚点偏移
  //   (重启后仍走锚定快开, 不回退到"重排几百页"); 非锚定写 0xFFFFFFFF 无效标记(退回旧行为)。
  uint8_t data[8];
  data[0] = page & 0xFF;
  data[1] = (page >> 8) & 0xFF;
  data[2] = 0;
  data[3] = 0;
  uint32_t offVal = 0xFFFFFFFFu;
  if (anchorReading_ && !anchorChain_.empty()) {
    offVal = static_cast<uint32_t>(anchorChain_[anchorReadIdx_]);
  }
  data[4] = offVal & 0xFF;
  data[5] = (offVal >> 8) & 0xFF;
  data[6] = (offVal >> 16) & 0xFF;
  data[7] = (offVal >> 24) & 0xFF;
  if (!ProgressFile::writeAtomic(txt->getCachePath(), data, sizeof(data))) {
    LOG_ERR("TRS", "Failed to save progress-to-page: page %d", page);
  } else {
    LOG_INF("TRS", "Saved progress-to-page: %d off=%u (will resume here after reboot)", page, (unsigned)offVal);
  }
}

void TxtReaderActivity::loadProgress() {
  HalFile f;
  if (Storage.openFileForRead("TRS", txt->getCachePath() + "/progress.bin", f)) {
    // [2026-11-27 锚定阅读·progress v2] 尽量读 8 字节([page u16][rsv u16][offset u32 LE]);
    //   旧 4 字节文件只读到 4 字节(n==4), 无偏移 → 沿用旧行为(远页等索引)。offset=0xFFFFFFFF
    //   为无效标记(越界同样弃用), 有效时存入 resumeOffset_, 供 render 远页分支锚定快开。
    uint8_t data[8];
    const int n = f.read(data, sizeof(data));
    if (n >= 4) {
      currentPage = data[0] + (data[1] << 8);
      // 仅当索引已完整(eofReached_, totalPages 精确)才用 totalPages 钳制; 构建期间 totalPages 为估算值,
      // 用之钳制会把靠后的恢复进度错截到估算页数内。ensurePageBuilt 会在 render 中按需扩展到 currentPage。
      if (eofReached_ && currentPage >= totalPages) {
        currentPage = totalPages - 1;
      }
      if (currentPage < 0) {
        currentPage = 0;
      }
      if (n == 8) {
        const uint32_t off = static_cast<uint32_t>(data[4]) | (static_cast<uint32_t>(data[5]) << 8) |
                             (static_cast<uint32_t>(data[6]) << 16) | (static_cast<uint32_t>(data[7]) << 24);
        if (off != 0xFFFFFFFFu && off < txt->getFileSize()) {
          resumeOffset_ = off;
          resumeOffsetValid_ = true;
        }
      }
      LOG_DBG("TRS", "Loaded progress: page %d/%d resumeOff=%u valid=%d", currentPage, totalPages,
              (unsigned)resumeOffset_, (int)resumeOffsetValid_);
    }
  }
}

bool TxtReaderActivity::loadPageIndexCache() {
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);  // [2026-11-05 并发修复] 读缓存落索引态, 与构建/翻页路径串行化
  // Cache file format (using serialization module):
  // - uint32_t: magic "TXTI"
  // - uint8_t: cache version
  // - uint32_t: file size (to validate cache)
  // - int32_t: viewport width
  // - int32_t: lines per page
  // - int32_t: font ID (to invalidate cache on font change)
  // - int32_t: screen margin (to invalidate cache on margin change)
  // - uint8_t: paragraph alignment (to invalidate cache on alignment change)
  // - uint32_t: total pages count
  // - N * uint32_t: page offsets

  // [2026-10-26 驻留防御] 入口先复位驻留态: 函数内任何早退(无缓存/magic/version/排版参数校验失败)
  //   都必须回到"索引在 pageOffsets RAM"的常规形态, 防止残留 indexOnSd_=true 让 pageOffsetAt 去读旧 SD 索引。
  //   [2026-10-27 流式落盘] 流式状态成员一并复位。
  indexOnSd_ = false;
  indexOffsetsStart_ = 0;
  sdIndexPages_ = 0;
  sdAppendBuf_.clear();
  indexNumPagesPos_ = 0;
  lastIndexOffset_ = 0;

  std::string cachePath = txt->getCachePath() + "/index.bin";
  HalFile f;
  if (!Storage.openFileForRead("TRS", cachePath, f)) {
    LOG_DBG("TRS", "No page index cache found");
    return false;
  }

  // Read and validate header using serialization module
  uint32_t magic;
  serialization::readPod(f, magic);
  if (magic != CACHE_MAGIC) {
    LOG_DBG("TRS", "Cache magic mismatch, rebuilding");
    return false;
  }

  uint8_t version;
  serialization::readPod(f, version);
  if (version != CACHE_VERSION) {
    LOG_DBG("TRS", "Cache version mismatch (%d != %d), rebuilding", version, CACHE_VERSION);
    return false;
  }

  uint32_t fileSize;
  serialization::readPod(f, fileSize);
  if (fileSize != txt->getFileSize()) {
    LOG_DBG("TRS", "Cache file size mismatch, rebuilding");
    return false;
  }

  int32_t cachedWidth;
  serialization::readPod(f, cachedWidth);
  if (cachedWidth != viewportWidth) {
    LOG_DBG("TRS", "Cache viewport width mismatch, rebuilding");
    return false;
  }

  int32_t cachedLines;
  serialization::readPod(f, cachedLines);
  if (cachedLines != linesPerPage) {
    LOG_DBG("TRS", "Cache lines per page mismatch, rebuilding");
    return false;
  }

  int32_t fontId;
  serialization::readPod(f, fontId);
  if (fontId != cachedFontId) {
    LOG_DBG("TRS", "Cache font ID mismatch (%d != %d), rebuilding", fontId, cachedFontId);
    return false;
  }

  int32_t margin;
  serialization::readPod(f, margin);
  if (margin != cachedScreenMargin) {
    LOG_DBG("TRS", "Cache screen margin mismatch, rebuilding");
    return false;
  }

  uint8_t alignment;
  serialization::readPod(f, alignment);
  if (alignment != cachedParagraphAlignment) {
    LOG_DBG("TRS", "Cache paragraph alignment mismatch, rebuilding");
    return false;
  }

  uint8_t cachedLineSpacing;
  serialization::readPod(f, cachedLineSpacing);
  if (cachedLineSpacing != SETTINGS.effLineSpacingPct()) {
    LOG_DBG("TRS", "Cache line spacing mismatch, rebuilding");
    return false;
  }
  uint8_t cachedParaSpacing;
  serialization::readPod(f, cachedParaSpacing);
  if (cachedParaSpacing != SETTINGS.effExtraParagraphSpacing()) {
    LOG_DBG("TRS", "Cache paragraph spacing mismatch, rebuilding");
    return false;
  }
  // [2026-11-25 v8] 词间距/字间距/段落缩进: 三者都改变断行点, 头校验失配即重建。
  uint8_t cachedWordSpacing;
  serialization::readPod(f, cachedWordSpacing);
  if (cachedWordSpacing != SETTINGS.effWordSpacingPct()) {
    LOG_DBG("TRS", "Cache word spacing mismatch, rebuilding");
    return false;
  }
  uint8_t cachedLetterSpacing;
  serialization::readPod(f, cachedLetterSpacing);
  if (cachedLetterSpacing != SETTINGS.effLetterSpacingPx()) {
    LOG_DBG("TRS", "Cache letter spacing mismatch, rebuilding");
    return false;
  }
  uint8_t cachedIndentChars;
  serialization::readPod(f, cachedIndentChars);
  if (cachedIndentChars != SETTINGS.effParaIndentChars()) {
    LOG_DBG("TRS", "Cache paragraph indent mismatch, rebuilding");
    return false;
  }

  indexNumPagesPos_ = f.position();  // [2026-10-27 流式落盘] 记录头部 numPages 字段位置(驻留态 flush 回写用)
  uint32_t numPages;
  serialization::readPod(f, numPages);

  // [2026-09-18] eofReached_ 标志: 部分索引(未到 EOF)也允许落盘, 故缓存须记录是否完整,
  //   不可再硬编码 true(否则部分缓存被误判为整本 → 钳断导航且永不续建, 见 savePageIndexCache)。
  uint8_t eofFlag = 0;
  serialization::readPod(f, eofFlag);

  // [2026-10-26 索引 SD 驻留·大书按需加载] 大书(索引 > 4KB, 即 >1024 页)不再把整本偏移表装进 RAM:
  //   只读头部拿 numPages + eofFlag, pageOffsets 保持【空】, 之后每页起点由 pageOffsetAt()
  //   按页号 O(1) seek index.bin 直读(定长 4B LE 记录, 表起始位置 = 此刻 f.position())。
  //   动机: 7649 页书索引 30.6KB, 与 52KB _prevFb 在 296KB 堆上不可兼得 —— 三档阶梯/借帧/内存体检
  //   都只是把崩溃点挪来挪去; 驻留模式直接消掉这 30KB, 重开场景堆余量恢复到中小书水平
  //   (构建后 _prevFb 归还也大概率成功 → 大书不再需要静默重启)。
  //   indexOffsetsStart_ 此处记录, 不硬编码头部长度(格式演进鲁棒)。
  //   [2026-10-27 流式落盘] 去掉 eofFlag!=0 门槛: 部分索引(上次构建中断/跳转只建到目标页)同样驻留 ——
  //   eofReached_ 据头部 eofFlag 恢复, 未到 EOF 时构建循环从最后一条记录续建(indexAppend 边写边传)。
  //   部分驻留下 totalPages 保持估算值(仅 eof 时设精确值), 与 RAM 部分缓存同语义。
  if (static_cast<size_t>(numPages) * sizeof(uint32_t) > kSdResidentIndexBytes) {
    indexOnSd_ = true;
    indexOffsetsStart_ = f.position();
    pageOffsets.clear();      // 驻留模式: RAM 偏移表恒空(释放任何残留)
    eofReached_ = (eofFlag != 0);  // 头部 eofFlag=1: 完整索引在 SD, 所有页直接可用
    sdIndexPages_ = static_cast<int>(numPages);  // 盘上已落盘页数(flush 从此处续写)
    sdAppendBuf_.clear();     // 会话内增量缓冲从空开始
    // [2026-11-05 并发修复·污染消毒] 顺序扫全表校验【严格递增】: 本修复落地前的并发双扩曾把"重复页起点"
    //   写进 index.bin(实测相邻两条 offset 相同, p35=p36=9665), 读回后页号错位依旧"两页一样"。
    //   定长 4B LE 记录顺序读全表(7000 页 ≈ 28KB, 毫秒级), 任一违规整份作废 → return false 走全量
    //   重建, 历史污染缓存自愈。扫完后文件游标停在表尾, 下方 last-record 读取自带 seekSet 不受影响。
    bool sdTableMonotonic = true;
    uint32_t prevRec = 0;
    for (uint32_t i = 0; i < numPages; ++i) {
      uint32_t rec = 0;
      if (f.read(&rec, sizeof(uint32_t)) != static_cast<int>(sizeof(uint32_t))) {
        sdTableMonotonic = false;  // SD 瞬时读失败: 与 last-record 读失败同策略, 宁慢勿错
        break;
      }
      if (i > 0 && rec <= prevRec) {
        LOG_ERR("TRS", "loadPageIndexCache: non-monotonic SD record at page %u (%u <= %u) -> invalidate cache",
                (unsigned)i, (unsigned)rec, (unsigned)prevRec);
        sdTableMonotonic = false;
        break;
      }
      prevRec = rec;
    }
    if (!sdTableMonotonic) {
      indexOnSd_ = false;
      indexOffsetsStart_ = 0;
      sdIndexPages_ = 0;
      sdAppendBuf_.clear();
      indexNumPagesPos_ = 0;
      lastIndexOffset_ = 0;
      eofReached_ = false;
      return false;  // 调用方(initializeReader)走全量重建
    }
    if (eofReached_) totalPages = static_cast<int>(numPages);  // 仅完整索引才设精确总页数
    // 读最后一条记录作为续建起点(indexAppend 镜像 lastIndexOffset_, 构建循环免 SD 回读)。
    //   读失败必须整体作废缓存: lastIndexOffset_ 若留 0, 续建会把"偏移 0"当新页追加, 污染整张
    //   偏移表(页号与偏移错位)。返回 false → initializeReader 走全量重建, 宁慢勿错。
    lastIndexOffset_ = 0;
    if (numPages > 0) {
      uint32_t last = 0;
      if (f.seekSet(indexOffsetsStart_ + (static_cast<size_t>(numPages) - 1u) * sizeof(uint32_t)) &&
          f.read(&last, sizeof(uint32_t)) == static_cast<int>(sizeof(uint32_t))) {
        lastIndexOffset_ = last;
      } else {
        LOG_ERR("TRS", "loadPageIndexCache: SD-resident last-record read failed -> invalidate cache");
        indexOnSd_ = false;
        indexOffsetsStart_ = 0;
        sdIndexPages_ = 0;
        eofReached_ = false;
        return false;
      }
    }
    lastSavedIndexSig_ = 0;   // 驻留态走增量 flush(savePageIndexCache 转发), 整表签名无意义
    LOG_INF("TRS", "loadPageIndexCache: SD-resident index (%u pages, eof=%d, > %uB threshold) -> header only, offsets stay on SD",
            (unsigned)numPages, (int)eofReached_, (unsigned)kSdResidentIndexBytes);
    return true;
  }

  // Read page offsets
  // [2026-10-26 精确 reserve + 前置闸门·基督山伯爵建索引闪退修复]
  //   背景: pageOffsets 已由 deque 改回 vector —— vector 倍增扩容(_M_realloc_append)需要「旧块+新块」
  //   同时存在的瞬时峰值(4000 页时 ≈ 8KB 旧 + 16KB 新), 而 34s 流式构建结束后堆已碎(largest 实测
  //   24.9~41.9KB 波动), operator new 失败 → -fno-exceptions 下 terminate→abort
  //   (addr2line 实证: buildIndexStreaming:1199 → loadPageIndexCache:1592 push_back → new → terminate)。
  //   旧"每 32 项查 <1KB"闸门只能挡住"堆已死", 挡不住"一次 20KB 级扩容", 形同虚设。
  //   修复: 读偏移前按文件头 numPages 【一次性精确 reserve】(单块 numPages×4B, 循环内永不扩容,
  //   消除倍增瞬时峰值), 并在 reserve 前用最大连续块做前置闸门 —— 不够就返回 false 走降级路径:
  //   · 构建末尾读回失败 → buildIndexStreaming 既有 fallback(eof=0 + ensurePageBuilt 懒建), 不崩;
  //   · 开书路径失败 → initializeReader 走全量重建(彼时 _prevFb 已借出, 构建有 52KB 余量)。
  //   作用: heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) -> size_t, 最大连续可分配块。
  pageOffsets.clear();
  {
    // [2026-10-26 三档阶梯·保住 _prevFb 优先] reserve 后循环内零扩容, 只需 numPages×4B 一块连续内存:
    //   档1 舒适: largest ≥ 精确+4KB → 直接装(谁都不动);
    //   档2 紧配: largest ≥ 精确+256B → 也直接装, 【保留 _prevFb】—— 实测重开场景 largest=31732B、
    //        索引 30596B, 差一点就够; 上一版 4KB 粗余量在此误判 → 借出 _prevFb → 52KB 基准回不来
    //        → 整会话每页白闪 880ms(用户实测炸裂)。紧配下零扩容零大分配, 安全。
    //   档3 借帧: 连紧配都不够才释放 _prevFb(幂等)重测 —— 牺牲差分换索引, 最后手段。
    //   都不行才 bail 走降级(构建末=懒建 / 开书=全量重建)。
    const size_t exactBytes = static_cast<size_t>(numPages) * sizeof(uint32_t);
    size_t largestNow = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    if (largestNow >= exactBytes + 4096u) {
      LOG_DBG("TRS", "loadPageIndexCache: comfy fit (largest=%uB >= %uB), keep everything",
              (unsigned)largestNow, (unsigned)(exactBytes + 4096u));
    } else if (largestNow >= exactBytes + 256u) {
      LOG_INF("TRS", "loadPageIndexCache: tight fit (largest=%uB, exact=%uB), keep _prevFb, no borrow",
              (unsigned)largestNow, (unsigned)exactBytes);
    } else {
      // 作用: display.releasePrevFrameBuffer() —— 释放 ~52KB 差分基准(幂等, null 时直接返回)。
      display.releasePrevFrameBuffer();
      largestNow = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
      LOG_INF("TRS", "loadPageIndexCache: released _prevFb for index load, largest now %uB",
              (unsigned)largestNow);
      if (largestNow < exactBytes + 256u) {
        LOG_ERR("TRS", "loadPageIndexCache: heap gate (largest=%uB < need=%uB for %u pages), bail",
                (unsigned)largestNow, (unsigned)(exactBytes + 256u), (unsigned)numPages);
        eofReached_ = false;
        return false;
      }
    }
    // 作用: vector::reserve(n) —— 一次性分配容纳 n 项的连续内存; 此后 push_back 不再触发扩容。
    pageOffsets.reserve(numPages);
  }

  for (uint32_t i = 0; i < numPages; i++) {
    uint32_t offset;
    serialization::readPod(f, offset);
    // [2026-11-05 并发修复·污染消毒] RAM 表同样校验严格递增: 历史污染缓存(相邻两条 offset 相同)
    //   读回后页号错位依旧"两页一样", 违规整份作废 → return false 走全量重建, 自愈。
    if (i > 0 && offset <= pageOffsets.back()) {
      LOG_ERR("TRS", "loadPageIndexCache: non-monotonic offset at page %u (%u <= %u) -> invalidate cache",
              (unsigned)i, (unsigned)offset, (unsigned)pageOffsets.back());
      pageOffsets.clear();
      pageOffsets.shrink_to_fit();
      eofReached_ = false;
      return false;
    }
    // [2026-10-26] reserve(numPages) 已保证容量, push_back 零扩容零堆分配(readPod 仅栈操作),
    //   原"每 32 项查 largest<1KB"闸门在紧配场景反而会误杀(余量仅 ~1KB 时差几百字节即触发
    //   → 白白放弃已加载的缓存重新构建), 已删除。
    pageOffsets.push_back(offset);
  }

  eofReached_ = (eofFlag != 0);
  // 完整构建: 精确总页数 = 索引页数; 部分构建: 保留估算总页数(estimateTotalPages 已在 initializeReader 算好),
  //   导航/渲染时由 ensurePageBuilt 在 pageOffsets 之后按需续建。
  if (eofReached_) {
    totalPages = pageOffsets.size();
  }
  LOG_DBG("TRS", "Loaded page index cache: %u pages (eof=%d)", (unsigned)pageOffsets.size(), (int)eofReached_);
  lastSavedIndexSig_ = computeIndexSig();  // 同步签名: 与已落盘内容一致, 后续无变化时不再重写
  return true;
}

uint32_t TxtReaderActivity::computeIndexSig() const {
  // 【作用】计算当前分页索引的廉价签名: 仅混入"会让 index.bin 字节变化"的字段(文件大小/视口/字体/边距/
  //         对齐/行距段距/页数/eof), 用于在 savePageIndexCache 入口快速判断索引内容是否与上次落盘一致,
  //         一致则跳过 SD 写盘, 消除菜单反复进出 / 重复跳页导致的同内容重写。
  // 【入参】无(读 this 成员与 SETTINGS)。
  // 【返回值】uint32_t —— 32-bit FNV-1a 哈希。
  uint32_t h = 2166136261u;  // FNV-1a offset basis
  auto mix = [&](uint32_t v) {
    h ^= v;
    h *= 16777619u;  // FNV-1a prime
  };
  mix(static_cast<uint32_t>(txt ? txt->getFileSize() : 0));
  mix(static_cast<uint32_t>(viewportWidth));
  mix(static_cast<uint32_t>(linesPerPage));
  mix(static_cast<uint32_t>(cachedFontId));
  mix(static_cast<uint32_t>(cachedScreenMargin));
  mix(static_cast<uint32_t>(cachedParagraphAlignment));
  mix(static_cast<uint32_t>(SETTINGS.effLineSpacingPct()));
  mix(static_cast<uint32_t>(SETTINGS.effExtraParagraphSpacing()));
  // [2026-11-25 v8] 词间距/字间距/段落缩进进签名(改变断行 → index.bin 内容变)。
  mix(static_cast<uint32_t>(SETTINGS.effWordSpacingPct()));
  mix(static_cast<uint32_t>(SETTINGS.effLetterSpacingPx()));
  mix(static_cast<uint32_t>(SETTINGS.effParaIndentChars()));
  mix(static_cast<uint32_t>(pageOffsets.size()));
  mix(static_cast<uint32_t>(eofReached_ ? 1u : 0u));
  return h;
}

void TxtReaderActivity::savePageIndexCache() const {
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);  // [2026-11-05 并发修复] 落盘与构建/翻页路径串行化
  // [2026-10-27 流式落盘] 驻留流式态: 不再整表重写(会以"0 页空表"覆盖 SD 上几千页的索引!), 改为
  //   flush 增量缓冲(sdAppendBuf_ 追加记录 + 头部 numPages/eof 回写)。const 方法调用非 const
  //   flushIndexAppend: savePageIndexCache 的 const 是历史签名(仅 lastSavedIndexSig_ 用 mutable),
  //   flush 只动流式状态成员, 不破坏逻辑只读性, 此处显式 const_cast 并注明。
  if (indexOnSd_) {
    const_cast<TxtReaderActivity*>(this)->flushIndexAppend();
    return;
  }
  // [2026-10-26 驻留] 兜底保留: 旧注释保留 —— 若未来出现"indexOnSd_=true 但 pageOffsets 非空"的
  //   异常态, 下方整表重写会用空表覆盖 SD 索引; 流式方案后 pageOffsets 与 indexOnSd_ 互斥恒成立。

  std::string cachePath = txt->getCachePath() + "/index.bin";

  // [2026-10-14] 签名未变(索引内容一致)→ 跳过 SD 写盘, 消除菜单反复进出 / 重复跳页的同内容重写。
  const uint32_t sig = computeIndexSig();
  if (sig == lastSavedIndexSig_) return;

  HalFile f;
  if (!Storage.openFileForWrite("TRS", cachePath, f)) {
    LOG_ERR("TRS", "Failed to save page index cache");
    return;
  }

  // Write header using serialization module
  serialization::writePod(f, CACHE_MAGIC);
  serialization::writePod(f, CACHE_VERSION);
  serialization::writePod(f, static_cast<uint32_t>(txt->getFileSize()));
  serialization::writePod(f, static_cast<int32_t>(viewportWidth));
  serialization::writePod(f, static_cast<int32_t>(linesPerPage));
  serialization::writePod(f, static_cast<int32_t>(cachedFontId));
  serialization::writePod(f, static_cast<int32_t>(cachedScreenMargin));
  serialization::writePod(f, cachedParagraphAlignment);
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effLineSpacingPct()));
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effExtraParagraphSpacing()));
  // [2026-11-25 v8] 词间距/字间距/段落缩进(三者都改变断行点, 必须进头校验)。
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effWordSpacingPct()));
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effLetterSpacingPx()));
  serialization::writePod(f, static_cast<uint8_t>(SETTINGS.effParaIndentChars()));
  serialization::writePod(f, static_cast<uint32_t>(pageOffsets.size()));
  serialization::writePod(f, static_cast<uint8_t>(eofReached_ ? 1 : 0));  // [2026-09-18] 记录是否完整构建: 部分索引也允许落盘

  // Write page offsets
  for (size_t offset : pageOffsets) {
    serialization::writePod(f, static_cast<uint32_t>(offset));
  }

  LOG_DBG("TRS", "Saved page index cache: %u pages (eof=%d)", (unsigned)pageOffsets.size(), (int)eofReached_);
  lastSavedIndexSig_ = sig;  // 仅成功落盘后更新签名, 下次同内容即跳过
}

ScreenshotInfo TxtReaderActivity::getScreenshotInfo() const {
  ScreenshotInfo info;
  info.readerType = ScreenshotInfo::ReaderType::Txt;
  if (txt) {
    const std::string t = txt->getTitle();
    snprintf(info.title, sizeof(info.title), "%s", t.c_str());
    // [2026-10-16] 填图书目录: 截图落到本书自身目录(FsHelpers::extractFolderPath 取 txt 文件父目录)
    const std::string dir = FsHelpers::extractFolderPath(txt->getPath());
    snprintf(info.directory, sizeof(info.directory), "%s", dir.c_str());
  }
  info.currentPage = currentPage + 1;
  info.totalPages = totalPages;
  info.progressPercent = totalPages > 0 ? static_cast<int>((currentPage + 1) * 100.0f / totalPages + 0.5f) : 0;
  if (info.progressPercent > 100) info.progressPercent = 100;
  return info;
}

// =====================================================================
// [2026-09-12] 阅读菜单 / 书签 / 自动翻页 / 深色 / 阅读时长 相关实现
// =====================================================================

void TxtReaderActivity::recomputeLayout() {
  // 缓存当前排版相关设置, 供缓存校验(字体/边距/方向/行距段距 任一变化都需重排)
  cachedFontId = SETTINGS.getReaderFontId();
  cachedScreenMargin = SETTINGS.effScreenMargin();
  // [2026-11-26 本书样式] 对齐走【生效值】(本书覆盖激活 → 本书记录的默认/用户对齐):
  //   旧写法取全局值 → 本书把对齐设成"截断"(默认配置)而全局是其它值时, TXT 正文
  //   仍按全局对齐渲染, 本书的这项设置形同虚设。缓存头也记生效值, 口径一致。
  cachedParagraphAlignment = SETTINGS.effParagraphAlignment();

  // 计算可视区域四边距(随方向变化), 全局边距外再各 +20 左右留白
  // [2026-10-28 用户指令·外边距 +10] 文本块外边距整体再加 kTextOuterMargin(10)px 四边, 让正文与屏幕边缘留更多空隙。
  const int kTextOuterMargin = 10;
  renderer.getOrientedViewableTRBL(&cachedOrientedMarginTop, &cachedOrientedMarginRight, &cachedOrientedMarginBottom,
                                   &cachedOrientedMarginLeft);
  cachedOrientedMarginTop += cachedScreenMargin + kTextOuterMargin;
  cachedOrientedMarginLeft += cachedScreenMargin + 20 + kTextOuterMargin;
  cachedOrientedMarginRight += cachedScreenMargin + 20 + kTextOuterMargin;
  const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();
  cachedOrientedMarginBottom += std::max(static_cast<int>(cachedScreenMargin), static_cast<int>(statusBarHeight)) + kTextOuterMargin;

  viewportWidth = renderer.getScreenWidth() - cachedOrientedMarginLeft - cachedOrientedMarginRight;
  const int viewportHeight = renderer.getScreenHeight() - cachedOrientedMarginTop - cachedOrientedMarginBottom;

  // 行距(紧/常/宽): 经压缩系数作用于每行步进, 同时决定每页行数。
  const float compression = SETTINGS.getReaderLineCompression();
  lineAdvancePx_ = renderer.getLineHeight(cachedFontId, compression);
  if (lineAdvancePx_ < 1) lineAdvancePx_ = 1;
  linesPerPage = viewportHeight / lineAdvancePx_;
  if (linesPerPage < 1) linesPerPage = 1;
  // [2026-10-27 用户指令·SD 字体页行数封顶] SD 卡字体(NotoSansSC 等)的字形位图要从 SD 装进堆上
  //   mini arena(字形预算见 SdCardFont.cpp kPrewarmBitmapBudgetCap), ÷ ~220B/汉字 ≈ 可容字形数;
  //   满页 15 行中文要 112~134 个不同字形 → 超出的走 overflow 池(32 槽)逐字 SD 装载,
  //   堆谷底(largest 3-4KB)时装载失败 = 大面积空方块(2026-10-27《阮陈恩静》log: not-found 512/647)。
  //   修法(用户拍板): SD 字体阅读时把每页行数封顶到 kSdFontMaxLinesPerPage —— 一页字数少了,
  //   不同字形数落在覆盖圈内, 全页字形缓存可容, SD 逐字装载近乎归零。
  //   内置 flash 字体字形从 flash 直读永不断供, 不封顶(英文书/内置字体零影响)。
  //   注意: linesPerPage 进 index.bin 头部校验字段(cachedLines), 封顶值变化会自动作废旧索引缓存重建。
  // [2026-11-22 行数 8→10] 视频帧释放后堆余量增大, 字形预算上限 16KB→22KB: mini ≈100 + overflow 32
  //   ≈ 132 distinct 覆盖圈, 10 行(~160 字)落在覆盖圈内。
  if (renderer.isSdCardFont(cachedFontId) && linesPerPage > kSdFontMaxLinesPerPage) {
    LOG_INF("TRS", "recomputeLayout: SD font -> cap lines/page %d -> %d (glyph budget)", linesPerPage,
            kSdFontMaxLinesPerPage);
    linesPerPage = kSdFontMaxLinesPerPage;
  }
  // [2026-11-26 行距修复·真机反馈"调多少都一动不动"] 旧逻辑: 行高先按 compression 算 → linesPerPage
  //   被 SD 封顶钳到 kSdFontMaxLinesPerPage → 撑满 spread = viewport/封顶行数, 该值与 compression
  //   完全无关 —— 封顶生效的紧侧各档(0.833~1.333)步进全是固定 viewport/10, 行距档位形同虚设。
  //   【怎么改】撑满节奏随 compression 等比缩放(EPUB ChapterHtmlSlimParser::addLineToPage 同款):
  //   spread = (viewport/封顶行数)×compression, 撑满后按新步进重算并重新钳制每页行数。
  //   默认档(+20%, compression=1.0)与旧版完全一致; 紧档行距真变密(代价: 页底留白增多,
  //   封顶行数是字形缓存内存红线不能放宽), 松档行距真变疏。内置 flash 字体不撑满, 不受影响。
  if (renderer.isSdCardFont(cachedFontId) && linesPerPage > 0) {
    const int spreadLineAdvance =
        static_cast<int>((viewportHeight / kSdFontMaxLinesPerPage) * compression);
    if (spreadLineAdvance > lineAdvancePx_) lineAdvancePx_ = spreadLineAdvance;
    // 撑满改变了步进 → 每页行数按新步进重算; 紧档步进变小, 行数会超封顶, 必须重新钳制。
    linesPerPage = viewportHeight / lineAdvancePx_;
    if (linesPerPage > kSdFontMaxLinesPerPage) linesPerPage = kSdFontMaxLinesPerPage;
    if (linesPerPage < 1) linesPerPage = 1;
  }

  // 段距: extraParagraphSpacing(0 关 / 1 常 / 2 宽) → 段落间额外空视觉行数(默认 1=不额外, 与旧行为一致)
  extraParagraphBlankLines_ =
      SETTINGS.effExtraParagraphSpacing() ? (static_cast<int>(SETTINGS.effExtraParagraphSpacing()) - 1) : 0;

  LOG_DBG("TRS", "Viewport: %dx%d, lineAdvance=%d, lines/page: %d, paraBlank=%d", viewportWidth, viewportHeight,
          lineAdvancePx_, linesPerPage, extraParagraphBlankLines_);
}

void TxtReaderActivity::openReaderMenu() {
  if (!txt) return;
  const int displayPage = currentPage + 1;
  // 全书进度%: (currentPage+1)/totalPages*100, 四舍五入并钳到 [0,100]。
  //   钳制原因: 索引构建中 totalPages 为估算值, currentPage 可能 ≥ totalPages → 百分比超 100(如 105%)。
  //   与 onExit() 的上报百分比(行 80-83)和状态栏 progress(行 936)保持一致的钳制策略。
  const int bookProgressRaw = totalPages > 0
      ? static_cast<int>((currentPage + 1) * 100.0f / totalPages + 0.5f)
      : 0;
  const int bookProgress = (bookProgressRaw < 0) ? 0 : (bookProgressRaw > 100 ? 100 : bookProgressRaw);
  // 实时累计: 已存秒数 + 本次会话已过的秒数
  const uint32_t liveSeconds = readingSecondsTotal_ + (millis() - sessionStartMs_) / 1000;
  // 作用: startActivityForResult(...) —— 把菜单压栈, 其 result 经 lambda 回传(复用工程通用 MenuResult/PageResult)。
  //   menu.action 选中动作; menu.lineSpacing/pageTurnOption/orientation 即使取消也回传当前值。
  startActivityForResult(
      std::make_unique<TxtReaderMenuActivity>(renderer, mappedInput, txt->getTitle(), liveSeconds, bookProgress,
                                              displayPage, totalPages, SETTINGS.orientation, autoTurnOption_,
                                              SETTINGS.readerDarkMode, SETTINGS.effLineSpacingPct(),
                                              !eofReached_),
      [this](const ActivityResult& result) {
        // 作用: std::holds_alternative —— 判断 result.data 当前实际承载的变体类型。
        //   GO_TO 跳转页由菜单直接回传 PageResult, 其它动作回传 MenuResult。
        if (std::holds_alternative<PageResult>(result.data)) {
          const auto& pr = std::get<PageResult>(result.data);
          uint32_t page = (pr.page > 0) ? pr.page - 1 : 0;  // 输入 1-indexed 显示页, 内部 0-indexed
          LOG_INF("TRS", "GO_TO pr.page=%u -> page %d", (unsigned)pr.page, (int)page);
          // [2026-10-26 惰性索引] 不再因"未覆盖"直接拒绝: 直接交 requestJumpToPage, 它内部判断 ——
          //   已覆盖则瞬时直跳; 未覆盖则进入 rebuildPending_ 协作态, 由 loop 预算式续建到目标页
          //   (带"正在索引"进度弹窗, 短暂延迟), 收尾自动定位画出目标页。随机跳转即此路径。
          ignoreNextConfirmRelease_ = true;  // 吞掉菜单确认键的释放沿(防进度弹窗刚出就被释放沿关掉)
          autoTurnLastMs_ = millis();       // 跳页属用户导航 → 重置自动翻页计时
          requestJumpToPage(static_cast<int>(page));
          return;
        }
        const auto& menu = std::get<MenuResult>(result.data);
        // 自动翻页间隔/方向/行距段距 总是应用(取消也回传当前值, 等价于"不改")
        autoTurnOption_ = menu.pageTurnOption;
        autoTurnLastMs_ = millis();
        applyPendingMenuSettings(menu);
        if (!result.isCancelled) {
          onReaderMenuConfirm(static_cast<TxtReaderMenuActivity::MenuAction>(menu.action));
        }
      });
}

void TxtReaderActivity::onReaderMenuConfirm(TxtReaderMenuActivity::MenuAction action) {
  switch (action) {
    case TxtReaderMenuActivity::MenuAction::BOOKMARKS: {
      // 打开 TXT 书签列表(嵌套子活动); 选中某书签后回传 PageResult, 由本 lambda 跳转。
      // [2026-10-26 驻留] 原传 pageOffsets const 引用(大书驻留态为空 → 反查恒 0 页), 改注入反查回调,
      //   内部统一走本活动 pageIndexForOffset(RAM 二分 / SD 二分两态通吃); 父活动栈式存活, this 稳定。
      // [2026-11-23 迭代18 用户指令] 标记"从菜单进入书签列表": 列表 Back 取消时重开菜单
      //   (见下方 result lambda 的取消分支)。
      reopenMenuAfterBookmarksCancel_ = true;
      auto bm = std::make_unique<TxtReaderBookmarksActivity>(
          renderer, mappedInput, txt->getPath(),
          [this](size_t off) { return pageIndexForOffset(off); });
      startActivityForResult(std::move(bm), [this](const ActivityResult& result) {
        if (std::holds_alternative<PageResult>(result.data)) {
          reopenMenuAfterBookmarksCancel_ = false;  // 正常打开书签: 清除标记
          const auto& pr = std::get<PageResult>(result.data);
          uint32_t page = (pr.page > 0) ? pr.page - 1 : 0;
          // [2026-11-05 诊断·两页相同取证] 书签回传页号(1-based pr.page)与换算后的 0-based 跳转目标,
          //   与 GO_TO 分支的 "GO_TO pr.page=" 日志同构对拍; curBefore 记录跳转前所在页。
          LOG_INF("TRS", "[BMJUMP] bookmark PageResult pr.page=%u -> jump p%u (curBefore=%d)",
                  (unsigned)pr.page, (unsigned)page, currentPage);
          // [2026-10-26 惰性索引] 同 GO_TO: 直接交 requestJumpToPage, 未覆盖时按需续建到目标页(带进度弹窗)。
          ignoreNextConfirmRelease_ = true;  // 吞掉确认键释放沿, 防进度弹窗刚出即被关掉
          autoTurnLastMs_ = millis();       // 书签跳页属用户导航 → 重置自动翻页计时(Q10)
          requestJumpToPage(static_cast<int>(page));
          return;
        }
        // [2026-11-23 迭代18 用户指令] 书签页返回上一级 → 回菜单页(Back/空列表路径均为取消结果)。
        if (result.isCancelled && reopenMenuAfterBookmarksCancel_) {
          reopenMenuAfterBookmarksCancel_ = false;
          openReaderMenu();
        }
      });
      break;
    }
    case TxtReaderMenuActivity::MenuAction::REBUILD_INDEX:
      // [2026-10-27 用户指令] 重建索引 = 删除旧索引(index.bin) + 重跑首次打开的全量建索引流程
      //   (原为 rebuildIndex(false) 懒重建: 不删盘上索引、后台分帧扩展)。函数内已含 requestUpdate()。
      rebuildIndexFull();
      break;
    case TxtReaderMenuActivity::MenuAction::DARK:
      // [2026-11-23 用户指令"深色做成记忆开关"] "深色"项 = 持久化开关切换: 翻转
      //   SETTINGS.readerDarkMode 并落盘 NVS(下次打开图书按开关状态进入深色; 恢复出厂回关),
      //   同时应用到 facade 层反色。反色状态仍限定在阅读会话内(onEnter 应用/onExit 恢复,
      //   见两处注释) —— 主页/文件浏览器等其它界面永不被反色。阅读会话内打开的子界面
      //   (阅读菜单/书签页等)会跟随反色, 属预期(整屏一致, 退出阅读即恢复)。
      // 作用: display.setInverted(bool) —— facade 层推屏整帧取反(帧缓冲逻辑色不变, 无需逐页刷新)。
      SETTINGS.readerDarkMode = SETTINGS.readerDarkMode ? 0 : 1;
      display.setInverted(SETTINGS.readerDarkMode != 0);
      SETTINGS.saveToFile();
      requestUpdate();
      break;
    case TxtReaderMenuActivity::MenuAction::EXIT_READING:
      onGoHome();
      break;
    case TxtReaderMenuActivity::MenuAction::TEXT_SETTINGS: {
      // [2026-11-25 用户指令] 文字设置面板(Kindle 式: 字体/字号/布局/样式)。面板内只持快照,
      //   Back 退出时逐项 diff, 有变化才回写并回传 layoutChanged=true。
      //   [2026-11-26 本书样式] 传入 SETTINGS.bookStyle 地址 + 本书缓存目录: 本书有样式
      //   档案(bookStyle.active)时面板快照源/回写目标/字号目标整体切到本书记录, 提交写
      //   bookstyle.bin(不动全局/NVS); 无档案的书仍走全局行为。bookCachePath 传 .c_str()
      //   安全: 面板 ctor 即拷入自身 std::string。
      //   此时重排: recomputeLayout()(行高/边距/每页行数重算) + rebuildIndex(true)(索引头校验
      //   不匹配即分帧懒重建, 字节 offset 锚点保位 —— 停在同一阅读位置附近)。取消/无变化 →
      //   layoutChanged=false, 零重排零落盘(防 flash 磨损)。
      startActivityForResult(
          std::make_unique<TextSettingsPanelActivity>(renderer, mappedInput, &sdFontSystem.registry(),
                                                      &SETTINGS.bookStyle,
                                                      txt->getCachePath().c_str()),
          [this](const ActivityResult& result) {
            if (!result.isCancelled && std::get<TextSettingsResult>(result.data).layoutChanged) {
              recomputeLayout();
              rebuildIndex(true);
            }
            requestUpdate();
          });
      break;
    }
    case TxtReaderMenuActivity::MenuAction::AUTO_PAGE_TURN:
    // [2026-10-29] 隐藏"额外段落间距": EXTRA_SPACING 枚举已注释(见 TxtReaderMenuActivity.h), 此处同步注释以免编译失败。
    // case TxtReaderMenuActivity::MenuAction::EXTRA_SPACING:
    case TxtReaderMenuActivity::MenuAction::ORIENTATION:
    case TxtReaderMenuActivity::MenuAction::GO_TO:
      // 这些已在 applyPendingMenuSettings / 菜单内 PageJumpPopup 处理, 无需额外动作
      break;
  }
}

void TxtReaderActivity::applyPendingMenuSettings(const MenuResult& menu) {
  bool layoutChanged = false;     // 影响排版(方向/行距)→ 需重建索引
  bool settingsChanged = false;   // 任一持久化字段变化 → 需落盘 NVS

  // 方向: 仅在变化时才切 renderer 方向并重排(取消也回传当前值, 等价于不改)
  if (SETTINGS.orientation != menu.orientation) {
    SETTINGS.orientation = menu.orientation;
    ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
    layoutChanged = true;
    settingsChanged = true;
  }

  // 自动翻页间隔总是应用(取消也回传当前值)
  if (SETTINGS.readerAutoTurnOption != menu.pageTurnOption) {
    SETTINGS.readerAutoTurnOption = menu.pageTurnOption;
    settingsChanged = true;
  }

  // [2026-10-29] 隐藏"额外段落间距": EXTRA_SPACING 菜单入口已注释(见 TxtReaderMenuActivity), 此处不再由
  //   菜单驱动 extraParagraphSpacing; 仅保留 lineSpacing(行距压缩)的设置与持久化。真正生效处见
  //   CrossPointSettings::readerRenderSpec 对 extraParagraphSpacing 的注释(该值已关闭 → 不生效)。
  // 行距段距: 原由单一切换同时驱动 lineSpacing(压缩) 与 extraParagraphSpacing(段距)
  //   [2026-11-26 行距改倍数制] 行距 7 档倍数档(lineSpacingPct 0..6 = 1.0/1.1/1.2/1.3/1.45/1.6/1.75),
  //   菜单回传同值域(档位索引)。
  //   [2026-11-26 本书样式] 本书覆盖激活 → 写本书记录(不落盘 NVS, 退出面板/本书时随
  //   sidecar 持久化); 未激活 → 写全局(既有行为)。
  //   [2026-11-26 懒建档·用户指令"每本书独立"] 本书会话中无 sidecar 也必须建档后写本书
  //   —— 旧逻辑 active=false 时直写全局 NVS, 改这本书的行距会串到别的书(与面板同 bug)。
  const uint8_t targetLineSpacing = menu.lineSpacing;
  {
    const bool bookTarget = (txt != nullptr);  // 菜单 result 必然来自本书会话
    // 当前生效行距: 本书档案已存在 → 本书记录; 否则 → 全局值(=懒建档种子, 二者等价)。
    const uint8_t curLineSpacing = (bookTarget && SETTINGS.bookStyle.active)
                                       ? SETTINGS.bookStyle.lineSpacingPct
                                       : SETTINGS.lineSpacingPct;
    if (curLineSpacing != targetLineSpacing) {
      if (bookTarget && !SETTINGS.bookStyle.active) {
        // 懒建档: 种子 = 默认配置(与面板 ensureBookRecord 同源; 不是照抄全局 —— 照抄全局
        //   会把全局的字号/边距带进本书)。正常路径下不会走到(进书已套默认配置)。
        BookStylePref::applyToOverride(SETTINGS.bookStyle, BookStylePref::dataFromDefaults(&sdFontSystem.registry()));
        SETTINGS.bookStyle.active = true;
        LOG_INF("TRS", "Book style record created (seed=defaults): %s", txt->getCachePath().c_str());
      }
      uint8_t& lineSpacingTarget =
          bookTarget ? SETTINGS.bookStyle.lineSpacingPct : SETTINGS.lineSpacingPct;
      lineSpacingTarget = targetLineSpacing;
      layoutChanged = true;
      if (!bookTarget) {
        settingsChanged = true;  // 仅全局模式落盘 NVS
      } else if (txt) {
        // 本书模式: 菜单改行距也随书记忆 → 整套记录原子写回 bookstyle.bin sidecar。
        BookStylePref::write(txt->getCachePath(), BookStylePref::dataFromOverride(SETTINGS.bookStyle));
      }
    }
  }

  if (layoutChanged) {
    // 保留当前阅读位置后重建索引(字体/边距/方向/行距任一变化都需重排分页)
    recomputeLayout();
    rebuildIndex(true);
  }

  // [2026-10-14] 仅实际变化才写 NVS; 取消菜单(回传当前值)或选非持久项 → 跳过, 消除 flash 磨损。
  if (settingsChanged) {
    SETTINGS.saveToFile();
  }
  autoTurnLastMs_ = millis();
}

void TxtReaderActivity::addBookmark() {
  // [2026-10-26 驻留] 页起点统一走 pageOffsetAt(RAM 直取 / SD 直读), 不再依赖 pageOffsets 非空。
  if (!txt) return;
  size_t offset = 0;
  // [2026-11-27 锚定期菜单放行] 锚定中 currentPage 是粗页号(pageOffsetAt 必失败 → 旧逻辑直接
  //   abort, 长按书签无响应), 定位键改取锚点链当前阅读位置偏移(书签跳转按 offset 反查, 通用)。
  if (anchorReading_ && !anchorChain_.empty()) {
    offset = anchorChain_[anchorReadIdx_];
  } else if (!pageOffsetAt(currentPage, offset)) {
    LOG_ERR("TRS", "addBookmark: pageOffsetAt(%d) failed, abort", currentPage);
    return;
  }
  // 【诊断日志】确认本函数被调用, 以及当前页摘要来源是否为空(白屏时 currentPageLines 空 → 摘要空)
  LOG_DBG("TRS", "addBookmark: page=%d offset=%u currentPageLines=%u txt=%d",
          currentPage, (unsigned)offset, (unsigned)currentPageLines.size(), (int)(txt != nullptr));

  std::vector<TxtBookmarkEntry> bookmarks;
  TxtBookmarkFile::load(txt->getPath(), bookmarks);

  // 已存在该书签 → 再按一次视为移除(切换语义)
  const int idx = TxtBookmarkFile::indexOfOffset(bookmarks, offset);
  if (idx >= 0) {
    bookmarks.erase(bookmarks.begin() + idx);
    if (!TxtBookmarkFile::save(txt->getPath(), bookmarks)) {
      LOG_ERR("TRS", "Failed to save TXT bookmarks after delete");
    } else {
      LOG_INF("TRS", "Bookmark REMOVED at page %d (offset %u)", currentPage + 1, (unsigned)offset);
    }
    showToast(tr(STR_BOOKMARK_REMOVED));
    return;
  }

  TxtBookmarkEntry entry;
  entry.offset = offset;
  entry.page = currentPage;
  // 摘要: 取本页首个非空视觉行(前 1~2 行由 sanitize 截断控制), 清洗后作为辨识文字
  for (const auto& l : currentPageLines) {
    if (!l.empty()) {
      entry.summary = BookmarkUtil::sanitizeBookmarkSummary(l);
      break;
    }
  }
  entry.percentage = totalPages > 0 ? (currentPage + 1) / static_cast<float>(totalPages) : 0.0f;
  bookmarks.push_back(entry);
  TxtBookmarkFile::sortByOffset(bookmarks);
  if (!TxtBookmarkFile::save(txt->getPath(), bookmarks)) {
    LOG_ERR("TRS", "Failed to save TXT bookmark");
    return;
  }
  // 【诊断日志】添加成功: 打印落盘页码/偏移/摘要, 便于串口确认长按加书签确实生效
  LOG_INF("TRS", "Bookmark ADDED at page %d (offset %u) summary='%s'", currentPage + 1,
          (unsigned)offset, entry.summary.c_str());
  showToast(tr(STR_BOOKMARK_ADDED));
}

void TxtReaderActivity::rebuildIndex(bool keepPosition) {
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);  // [2026-11-05 并发修复] 清表+复位非原子, 与并发 ensurePageBuilt 串行化
  // [2026-10-26 驻留] 锚点偏移统一走 pageOffsetAt(驻留态 SD 直读; RAM 态直取 vector)。
  size_t anchorOffset = 0;
  if (keepPosition) {
    // [2026-11-27 锚定期菜单放行] 锚定中 currentPage 是粗页号(pageOffsetAt 会失败 → 旧逻辑
    //   静默回第 0 页丢位置), 真实阅读位置在锚点链上, 直接取链当前偏移重进锚定。
    if (anchorReading_ && !anchorChain_.empty()) {
      anchorOffset = anchorChain_[anchorReadIdx_];
      LOG_INF("TRS", "rebuildIndex: anchor reading -> capture chain offset %u as anchor", (unsigned)anchorOffset);
    } else {
      pageOffsetAt(currentPage, anchorOffset);  // 失败(理论不可达: 当前页必已建)则回第 0 页
    }
  }
  // [2026-10-26 驻留] 布局已变 → 旧驻留索引作废: 退出驻留态, 回到 pageOffsets RAM 懒重建路径
  //   (历史路径, 大书菜单重排在驻留特性引入前即验证稳定)。重建完成 eofReached_ 后照常落盘,
  //   下次开书 loadPageIndexCache 会按阈值重新进入驻留态。
  indexOnSd_ = false;
  indexOffsetsStart_ = 0;
  sdIndexPages_ = 0;        // [2026-10-27 流式落盘] 流式状态一并复位(布局已变, 旧索引作废)
  sdAppendBuf_.clear();
  indexNumPagesPos_ = 0;
  lastIndexOffset_ = 0;
  // [2026-09-14 WDT 修复·方案A] 改懒重建: 不再调 buildPageIndex() 全书同步分页 —— 3232 页的书在
  //   loopTask 里要排分钟级, Task WDT(5s)必爆(设置 Portrait 即崩的根因, backtrace:
  //   applyPendingMenuSettings:1085 → rebuildIndex → buildPageIndex:334)。改为与 initializeReader
  //   首屏秒开同构: 索引重置为只有第 0 页, 总页数先用估算值; keepPosition 时置 rebuildPending_,
  //   由 loop() 的 extendIndexToAnchor() 按时间预算增量扩展到 anchor 偏移被覆盖(期间 render 只画
  //   "Indexing..." 弹窗), 之后索引随正向翻页(ensurePageBuilt)与跳页(requestJumpToPage)按需续建(无后台全量补全)。
  pageOffsets.clear();
  pageOffsets.push_back(0);
  eofReached_ = false;
  prefetchValid_ = false;  // [翻页预取 2026-10-21] 布局重建, 页号语义全变, 陈旧预载作废(两分支均需)
  prefetchForPage_ = -1;
  jumpTargetPage_ = -1;  // [2026-09-18] 防御: 进入懒重建时清空远跳目标, 避免 loop() 误走 extendIndexToJumpTarget
  estimatedTotalPages_ = estimateTotalPages();
  totalPages = estimatedTotalPages_;  // 状态栏先显示 "当前页/~估算总页", eof 后由精确值覆盖
  if (keepPosition && anchorOffset > 0) {
    rebuildAnchorOffset_ = anchorOffset;
    rebuildPending_ = true;
    lastIndexingProgressTenth_ = 0;     // [2026-10-27 每10%] 重置进度台阶, 初始 0%(入口弹窗已画出)
    // [2026-11-27 锚定阅读·方案A] 改字体/布局后不再"等索引重排到原页才显示"(大书分钟级):
    //   立即以原位置偏移为锚点直渲正文(内容位置精确, 页号粗估算), 后台照旧 extendIndexToAnchor
    //   分帧补建(建到锚点即停), 完成后吸附精确页号。jumpTargetPage_ 维持 -1(上方已清), 走 anchor 路径。
    enterAnchorReading(anchorOffset);
  } else {
    rebuildPending_ = false;
    rebuildAnchorOffset_ = 0;
    lastIndexingProgressTenth_ = 0;
    currentPage = 0;
    // [2026-11-27 锚定阅读] 防御: 回第 0 页语义下不应残留任何锚定/恢复偏移态
    exitAnchorReading();
    resumeOffsetValid_ = false;
  }
  requestUpdate();  // 触发一帧: pending 时画 "Indexing..." 弹窗, 否则直接画第 0 页
}

// =====================================================================
//  rebuildIndexFull —— 菜单"重建索引": 删除旧索引 + 重跑首次打开的建索引流程
//  【作用】删除 SD 上的 index.bin(旧分页索引), 复位索引会话态后以 initialized=false
//         直接重跑 initializeReader() —— 与首次打开完全同一条代码路径:
//         loadPageIndexCache 必未命中 → buildPageIndex() 同步全量建索引(索引弹窗 +
//         借 _prevFb 52KB + buildIndexStreaming 顺序读 + 流式落盘新 index.bin)→
//         建完 loadProgress() 恢复存档阅读位置。构建失败(低堆 OOM / SD 读失败)沿用
//         首开的"静默重启重开本书"兜底; _prevFb 归还失败走 Msg7 重启重开。
//  【入参】无(依赖 txt / initialized / 各索引会话态成员)。
//  【返回值】无(void); 构建失败或 _prevFb 归还失败时经 silentRestart() 重启, 不返回。
// =====================================================================
void TxtReaderActivity::rebuildIndexFull() {
  if (!txt) return;  // 防御: 无书不可能走到这里(菜单仅在阅读会话内可达)

  // [2026-11-05 并发修复] ①②复位段持锁: 删盘/清表非原子, 防并发 ensurePageBuilt 读到"半清空"索引态。
  //   ③ initializeReader(含分钟级全量重建)必须持锁外执行 —— 由 indexBuilding_ 标志让并发构建快速返回。
  {
    std::lock_guard<std::recursive_mutex> lk(indexMutex_);

  // ① 删除盘上旧索引(index.bin): progress.bin(阅读进度)与书签文件保留不动。
  //    作用: Storage.remove(path) —— 删除 SD 卡文件(文件不存在时静默返回)。
  Storage.remove((txt->getCachePath() + "/index.bin").c_str());

  // ② 复位索引会话态到"尚未初始化"的干净形态(与构造后初值一致), 防陈旧状态渗入重建:
  indexOnSd_ = false;        // 退出驻留态(loadPageIndexCache 入口也会复位, 双保险)
  indexOffsetsStart_ = 0;
  sdIndexPages_ = 0;         // [2026-10-27 流式落盘] 流式状态一并复位
  sdAppendBuf_.clear();
  indexNumPagesPos_ = 0;
  lastIndexOffset_ = 0;
  eofReached_ = false;
  prefetchValid_ = false;    // 陈旧预载作废(重建后页号语义可能全变)
  prefetchForPage_ = -1;
  rebuildPending_ = false;   // 清懒重建协作态(若有), 防 loop() 继续跑旧的分帧扩展逻辑
  rebuildAnchorOffset_ = 0;
  jumpTargetPage_ = -1;
  // [2026-11-27 锚定阅读] 防御: 全量重建回到首开路径, 锚定/恢复偏移态一并清空
  exitAnchorReading();
  resumeOffsetValid_ = false;
  currentPage = 0;           // 先回第 0 页兜底; 建完索引后 initializeReader 尾部 loadProgress() 恢复存档位置
  initialized = false;       // 关键: 让下方 initializeReader() 真正重跑(否则入口 guard 直接返回)
  }

  // ③ 重跑首次打开的建索引流程(与 onEnter 后首帧 render 调 initializeReader 完全同路径):
  //    loadPageIndexCache(必未命中) → buildPageIndex 同步全量建索引(弹窗/借帧/流式落盘) →
  //    失败静默重启重开 / 成功 loadProgress 恢复存档位置 → initialized=true。
  //    WDT 安全: buildIndexStreaming 循环内 resetTaskWatchdogIfSubscribed() 喂狗(与首开同款)。
  initializeReader();

  requestUpdate();  // 触发一帧: 画恢复到的存档页(或第 0 页)
}

// 【作用】懒重建的预算式索引扩展: 每次调用最多花 kRebuildBudgetMs 把 pageOffsets 从最后一页
//         起点向后排版, 直到覆盖 rebuildAnchorOffset_(pageOffsets.back() > anchor)或到 EOF。
//         由 loop() 在 rebuildPending_ 期间反复调用 —— 每次返回到 Arduino 外层循环即可喂
//         Task WDT, 从根本上消除"菜单改方向/行距 → 全书同步分页卡死 loopTask"的 5s WDT abort。
// 【入参】无(依赖 rebuildAnchorOffset_ / pageOffsets / txt)。
// 【返回值】无(anchor 已覆盖或到 EOF 时置 rebuildPending_=false, currentPage 定位到 anchor 页)。
void TxtReaderActivity::extendIndexToAnchor() {
  if (!txt) {  // 防御: 无书不可能走到这里(rebuildIndex 仅菜单路径调用), 但兜底避免空引用
    rebuildPending_ = false;
    return;
  }
  // [2026-11-27 响应性修复] 用户刚有输入 → 本轮不补建, 让 loop 保持 ~10ms 一轮。
  //   补建每轮要排一整页(~1.3s), 期间主循环不采样 → 用户按的键在电平上不留痕。
  //   让位后 loop 立刻回到主循环, 按键必被采到(排版期还有补采样兜底, 双保险)。
  if (lastUserInputMs_ != 0 && (millis() - lastUserInputMs_) < 800u) {
    return;
  }
  // [2026-11-27 响应性修复] 等锁期间补采样按键(渲染任务可能正持锁排版 ~1.3s)
  auto lk = lockIndex(/*allowInputSampling=*/true);  // [2026-11-05 并发修复] 分帧扩索引全程持锁
  constexpr uint32_t kRebuildBudgetMs = 20;  // 每次主循环迭代的排版预算(与 extendIndexToJumpTarget 的 20ms 同量级)
  const TickType_t start = xTaskGetTickCount();
  const size_t fileSize = txt->getFileSize();
  while (!eofReached_) {
    if ((xTaskGetTickCount() - start) >= pdMS_TO_TICKS(kRebuildBudgetMs)) break;  // 预算用尽, 下次 loop 继续
    const size_t offset = lastIndexOffset();  // [2026-10-27 流式落盘] RAM/SD 双形态统一取最后一条页起点
    if (offset >= fileSize) {
      eofReached_ = true;
      break;
    }
    std::vector<std::string> tempLines;
    size_t nextOffset = offset;
    // allowInputSampling=true: 排版期补采样按键(单页 ~1.3s, 期间短按会整段丢失)
    if (!loadPageAtOffset(offset, tempLines, nextOffset, /*allowInputSampling=*/true)) {
      eofReached_ = true;
      break;
    }
    // [2026-11-27 v2 书页快照·零成本版] 同 extendIndexToJumpTarget: 直接取 builder 手里的
    //   tempLines 作预览, 不做第二次整页排版(内存回归修复)。
    captureIndexPreview(tempLines);
    if (nextOffset <= offset) {  // 无进展, 防死循环
      eofReached_ = true;
      break;
    }
    // [2026-10-27 扩容防爆] 容量将满(即将触发 vector 倍增)时先过安全闸: 从第 0 页建到数千页的 anchor
    //   同样会跨越 4096→8192 倍增(瞬时峰值 ~50KB), 碎片堆上 new 失败 = abort(与跳转构建同型)。
    //   [2026-10-27 流式落盘·边写边传] 堆不够 → 先转 SD 流式驻留继续建(RAM 恒 ~1KB, 几万页也装得下);
    //   仅 SD 写也失败才落盘重启降级(重启后索引已在 SD, 续建走驻留路径, 不再依赖 fresh 堆)。
    if (!indexOnSd_ && pageOffsets.size() >= pageOffsets.capacity() &&
        !ensureIndexCapacity(static_cast<int>(pageOffsets.size()) * 2)) {
      if (!convertIndexToSdResident()) {
        LOG_ERR("TRS", "extendIndexToAnchor: capacity gate + SD convert failed at %u pages -> silent reboot to anchor",
                (unsigned)pageOffsets.size());
        savePageIndexCache();          // RAM 态兜底: 部分索引落盘(重启后可从该点续载)
        rebuildPending_ = false;       // 清协作态再重启, 防重启路径残留旧标志
        const uint8_t reopenType =
            static_cast<uint8_t>(activityManager.readerReopenType() + 4);  // 7/8/9 回上一级 -> 11/12/13 重开本书
        NvsStore::instance().setReopenFile(reopenType, txt->getPath());
        GUI.drawPopup(renderer, tr(STR_JUMPING));  // 自行刷屏, 明示"正在跳转"
        delay(1200);                               // 等 e-ink 物理刷新(BUSY ~0.4-0.9s)再重启
        // [2026-11-02] 重启前真·黑刷已集中到 silentRestart() 内的 blackFlashBeforeRestart(), 此处删除避免双黑闪。

        silentRestart();                           // 软重启(堆全新) -> 重开本书续建/回进度页
        return;
      }
    }
    indexAppend(nextOffset);
    if (builtIndexPages() % 20 == 0) vTaskDelay(1);  // 周期性让出 CPU, 保持系统响应
    if (lastIndexOffset() > rebuildAnchorOffset_) break;  // 已越过 anchor, 该偏移必落在刚建好的某页内
  }
  // 收尾: anchor 已被覆盖(或索引已到 EOF)→ 定位页码、结束 pending 态并触发真正的页面重绘
  if (eofReached_ || lastIndexOffset() > rebuildAnchorOffset_) {
    if (eofReached_) {
      const int newTotal = builtIndexPages();  // [2026-10-27 流式落盘] 驻留流式态页数来自 SD+缓冲
      if (newTotal != totalPages) totalPages = newTotal;  // 精确总页数覆盖估算值
      savePageIndexCache();  // 与 extendIndexToJumpTarget 一致: 完整构建(到 EOF)后落盘缓存供下次秒开
    } else {
      // [2026-10-30 上探跟随] anchor 远于估算值(重建索引后定位远页): 已建页数超过估算,
      //   总页数须上浮, 避免 "当前页 > 总页数"(同正向翻页的上探逻辑)。
      const int built = builtIndexPages();
      const int shown = built > estimatedTotalPages_ ? built : estimatedTotalPages_;
      if (shown != totalPages) totalPages = shown;
    }
    // [2026-11-27 锚定阅读·方案A] 锚定态收尾:
    //   ① 用户锚定期翻页已越过当前建到的位置(链当前位置超前于索引) → 把扩展目标推进到链
    //      当前位置继续后台补建(保持协作态, 下帧继续), 不吸附;
    //   ② 阅读位置已被索引覆盖(或已到 EOF) → 吸附精确页号并结束协作态, 恢复正常渲染。
    //   非锚定(旧菜单懒重建)维持原行为: 直接定位到 anchor 页。
    if (anchorReading_ && !eofReached_ && lastIndexOffset() <= anchorChain_[anchorReadIdx_]) {
      rebuildAnchorOffset_ = anchorChain_[anchorReadIdx_];  // 目标跟进阅读位置, 继续补建
    } else if (anchorReading_) {
      snapAnchorAndExit();
      rebuildPending_ = false;
      requestUpdate();  // 画吸附后的精确页正文
    } else {
      rebuildPending_ = false;
      currentPage = pageIndexForOffset(rebuildAnchorOffset_);
      requestUpdate();  // 画 anchor 所在页(正文)
    }
  }
}

// =====================================================================
//  [2026-11-27 锚定阅读·方案A] 锚定态五个入口: enterAnchorReading / anchorTurn /
//  renderAnchorPage / snapAnchorAndExit / exitAnchorReading(声明处有完整设计注释)。
//  线程约定: anchorChain_/anchorReadIdx_ 与 loadPageAtOffset 的 chunkBuf_ 无内锁,
//  主任务(anchorTurn)与渲染任务(renderAnchorPage)可能并发 → 全部经 indexMutex_
//  串行化(递归锁, 与构建路径同锁, 无死锁风险)。
// =====================================================================
void TxtReaderActivity::enterAnchorReading(size_t offset) {
  // [2026-11-27 响应性修复] 链的读写跨任务(渲染任务压链尾 / 主循环读链) → 全程持 indexMutex_。
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);
  // 粗页号估算: 索引已建 ≥20 页时按"平均每页字节数"折算(开书锚定路径, 索引缓存已有部分页);
  // 否则沿用当前 currentPage(进度文件页号 / 换字体前的精确页号)—— 布局刚变过, 本就是粗值。
  // [2026-11-27 并发注意] builtIndexPages/lastIndexOffset 内部持递归锁; rebuildIndex 调用时
  // 已持锁, 重入安全; render 远页分支调用时无锁, 此处短暂串行(毫秒级)可接受。
  int rough = currentPage;
  const int built = builtIndexPages();
  const size_t lastOff = lastIndexOffset();
  if (built >= 20 && lastOff > 0) {
    const size_t avgBytesPerPage = lastOff / static_cast<size_t>(built);
    if (avgBytesPerPage > 0) {
      rough = static_cast<int>(offset / avgBytesPerPage);
    }
  }
  if (rough < 0) rough = 0;
  exitAnchorReading();          // 防御: 清残留态(正常入口时本就是干净态)
  resumeOffsetValid_ = false;   // 锚点偏移一次性消费, 防之后其它远页帧重复进锚定
  anchorReading_ = true;
  anchorChain_.clear();
  anchorChain_.push_back(offset);
  anchorReadIdx_ = 0;
  anchorPendingTurns_ = 0;      // 待翻页记账复位(进入锚定态时不该有残留)
  lastProgressAnchorIdx_ = 0;   // 进度落盘水位: 起始链下标(渲染任务推进后由 loop 任务补存)
  currentPage = rough;
  LOG_INF("TRS", "[ANCHOR] enter: off=%u rough p%d (built=%d lastOff=%u)", (unsigned)offset,
          rough, built, (unsigned)lastOff);
}

void TxtReaderActivity::anchorTurn(bool next) {
  if (!txt || !anchorReading_) return;
  // ★链首拒绝向前翻(2026-11-27 真机"按左右完全没响应"修复)★:
  //   idx=0 即链首=锚点 —— 锚定态存在的前提就是"索引还没建到锚点"(后台从第 0 页顺序补建,
  //   大书建到锚点要分钟级), 锚点【之前】的页一页都没建 → 向前翻无内容可画, 必然失败。
  //   旧实现照样把 pending 记成负数 → 欠账; 之后用户按"下一页"的每一次都只是在【抵消欠账】,
  //   pending 从负数爬回 0 之前一格都翻不动 —— 表现为"左右键完全没响应"
  //   (真机 log: turn prev: pending cap reached (-8) 之后连按 Right 只有 pending=-7→-6→-5,
  //   idx=0 / rough p895 恒不变, 全程零 consume)。修法: 链首向前翻【当场拒绝, 不记账】,
  //   欠账从根上不存在。idx>0 时(用户往后翻过再往回)链内回退合法, 不受影响。
  // [2026-11-27 方案C] 链首(idx=0)向前翻照常记账(负 pending, 上限 -8), 不再拒收:
  //   渲染任务在 renderAnchorPage() 消化段【现场反排前一页起点】(翻一页补一页, 与"下一页
  //   靠渲染顺带产出 nextOffset 压链尾"对称); 反排失败(书头/堆闸门)时余量在消化段丢弃。
  //   反排等待发生在渲染任务, 主循环保持采样不吞键, 不弹任何界面。
  // ★零排版 + 零阻塞★(2026-11-27 响应性修复):
  //   旧实现在这里排版一页拿"下一页起点"(~0.5-1.4s), 而本函数跑在 loop 任务(主循环)里 →
  //   期间 gpio.update() 不采样 → InputManager 只在"两次采样的电平差"上产生沿 →
  //   阻塞窗口内"按下又松开"的短按【整段丢失】
  //   (真机: [LOOP] New max loop duration: 1359 ms (activity: 1355 ms))。
  //   ★更隐蔽的二次坑★: 就算不排版, 这里若去取 indexMutex_ 也会阻塞 —— 渲染任务持那把锁
  //   排版 ~1.3s, 主循环跟着一起卡 → 按键照样丢。故本函数只改一个【原子计数器】,
  //   不碰链、不排版、不取任何锁; 由渲染任务在 renderAnchorPage() 里消化。
  //   语义: 正数=向后翻, 负数=向前翻(渲染任务统一套用)。
  if (next) {
    if (anchorPendingTurns_.load() < 8) {
      anchorPendingTurns_++;
      LOG_INF("TRS", "[ANCHOR] turn next: pending=%d idx=%d rough p%d", anchorPendingTurns_.load(),
              anchorReadIdx_, currentPage);
    } else {
      LOG_INF("TRS", "[ANCHOR] turn next: pending cap reached (8), ignore");
      return;
    }
  } else {
    if (anchorPendingTurns_.load() > -8) {
      anchorPendingTurns_--;
      LOG_INF("TRS", "[ANCHOR] turn prev: pending=%d idx=%d rough p%d", anchorPendingTurns_.load(),
              anchorReadIdx_, currentPage);
    } else {
      LOG_INF("TRS", "[ANCHOR] turn prev: pending cap reached (-8), ignore");
      return;
    }
  }
  requestUpdate();             // 触发渲染任务: 消化待翻页 + 画新页
  autoTurnLastMs_ = millis();  // 手动/自动翻页统一重置自动翻页计时(Q10)
}

void TxtReaderActivity::renderAnchorPage() {
  if (!txt || anchorChain_.empty()) return;
  // 持锁串行(见锚定态线程约定): 与主任务 anchorTurn 互斥, 防 chunkBuf_/链并发踩
  //   渲染任务: 禁采样(InputManager 非线程安全) → allowInputSampling=false。
  auto lk = lockIndex(/*allowInputSampling=*/false);
  // ① 消化待翻页(loop 任务只做原子记账, 零排版零阻塞): 链里已有下一页起点就推进一格。
  //    链恒比 readIdx 多一条(每次渲染当前页时把本页 nextOffset 压进链尾), 故正常都能推进。
  //    [2026-11-27 方案C] 链首(idx=0)的负 pending(用户按"上一页")不再丢弃: 现场【反排】
  //    前一页起点(reverseScanPrevPageStart, 与正向排版同一套断行代码 → 口径零漂移),
  //    头插进链后本帧即消化一页 —— "翻一页补一页", 与"下一页靠渲染顺带产出 nextOffset
  //    压链尾"完全对称。反排等待发生在渲染任务(本任务), 主循环不阻塞不吞键。
  bool reverseInserted = false;
  {
    const int pending = anchorPendingTurns_.exchange(0);
    int applied = 0;
    if (pending > 0) {
      while (applied < pending && anchorReadIdx_ + 1 < static_cast<int>(anchorChain_.size())) {
        anchorReadIdx_++;
        applied++;
        currentPage++;  // 粗页号同步推进(仅状态栏显示用, 吸附时被精确值覆盖)
      }
    } else if (pending < 0) {
      while (applied > pending && anchorReadIdx_ > 0) {
        anchorReadIdx_--;
        applied--;
        if (currentPage > 0) currentPage--;
      }
      // 链首反排: 还有未消化的负 pending 且已退到链头 → 反排前一页起点, 头插进链。
      //   反排只消化一页(单次成本 ~1-3 页排版量); 余量保留, 下帧继续(链内回退或再反排)。
      if (applied > pending && !anchorChain_.empty() && anchorChain_.front() > 0) {
        size_t prevStart = 0;
        if (reverseScanPrevPageStart(anchorChain_.front(), prevStart)) {
          anchorChain_.insert(anchorChain_.begin(), prevStart);
          reverseInserted = true;  // idx 保持 0 = prevStart(新链头), 统一流程渲染 + 漂移验证
          applied--;
          if (currentPage > 0) currentPage--;
          LOG_INF("TRS", "[ANCHOR] reverse prev page: off=%u -> prev=%u (idx back to 0, rough p%d)",
                  (unsigned)anchorChain_[1], (unsigned)prevStart, currentPage);
        }
      }
    }
    if (applied != pending) {
      if (pending < 0 && !reverseInserted && anchorReadIdx_ == 0) {
        // 反排失败(书头/堆闸门/超长无换行)或已到书头: 负欠账直接丢弃, 原地不动。
        //   【为什么丢弃】反排不可用时不欠账 —— 否则之后每次"下一页"都在抵消欠账,
        //   翻页纹丝不动(2026-11-27 "按左右完全没响应"的教训)。
        LOG_INF("TRS", "[ANCHOR] drop %d unfulfillable prev turn(s) at chain head", pending - applied);
      } else {
        // 余量(链尾还没延伸出下一页起点 / 反排后仍剩的负 pending)留到下一帧再消化。
        anchorPendingTurns_ += (pending - applied);
      }
    }
    if (applied != 0) {
      LOG_INF("TRS", "[ANCHOR] consume pending turns: applied=%d rest=%d idx=%d rough p%d", applied,
              anchorPendingTurns_.load(), anchorReadIdx_, currentPage);
    }
  }
  // 状态栏页号必须在消化待翻页【之后】取, 否则画的是上一页的粗页号。
  const int shown = currentPage < 0 ? 0 : currentPage;
  if (anchorReadIdx_ < 0 || anchorReadIdx_ >= static_cast<int>(anchorChain_.size())) return;
  const size_t off = anchorChain_[anchorReadIdx_];
  currentPageLines.clear();
  size_t nextOffset = 0;
  // [2026-11-28 跨页段落续行缩进修复] 锚定直渲同样带回首行段中标记(renderPage 首行缩进判定)。
  if (loadPageAtOffset(off, currentPageLines, nextOffset, /*allowInputSampling=*/false,
                       &curPageStartsMidPara_)) {
    // [2026-11-27 方案C·漂移防御] 反排候选排一页, 页末必须 == 原链首(= anchorChain_[1])。
    //   不等 = 反排口径与正向排版有差异(理论不该发生, 防御兜底) → 撤销链头原地不动,
    //   绝不渲染错位页(往前翻后再往后翻会内容重复/跳字)。
    if (reverseInserted) {
      if (anchorChain_.size() > 1 && nextOffset != anchorChain_[1]) {
        anchorChain_.erase(anchorChain_.begin());
        reverseInserted = false;
        if (currentPage > 0) currentPage++;   // 粗页号回退
        anchorPendingTurns_ -= 1;             // 这次没生效的翻页记回欠账(下帧重试)
        LOG_ERR("TRS", "[ANCHOR] reverse drift: prev page end=%u != chain[1]=%u -> revert",
                (unsigned)nextOffset, (unsigned)anchorChain_[1]);
      }
    }
    renderPage(shown);  // 状态栏页号为粗估算值; 吸附后由正常渲染管线校正
    // ② 把本页的"下一页起点"压入链尾 → 链恒比 readIdx 多一条 → loop 任务翻页零排版。
    //    去重条件: 只在比链尾更大时追加(往回翻时 nextOffset 已在链内, 不重复追加)。
    //    [2026-11-27 方案C] 反排页的 nextOffset == 原链首(已在链内) → 去重条件天然跳过。
    if (!reverseInserted && nextOffset > 0 &&
        (anchorChain_.empty() || nextOffset > anchorChain_.back())) {
      anchorChain_.push_back(nextOffset);
    }
    // ③ 还有待消化的翻页(链刚好不够长时) → 再触发一帧继续推进。
    if (anchorPendingTurns_ != 0) {
      requestUpdate();
    }
  } else {
    // SD 瞬时失败: 保持 clearScreen 后的黑屏, 下次翻页/渲染重试(与 skip-frame 同款宽容行为)
    LOG_INF("TRS", "[ANCHOR] renderAnchorPage load failed at off=%u, retry on next frame", (unsigned)off);
  }
}

void TxtReaderActivity::snapAnchorAndExit() {
  if (!anchorReading_ || anchorChain_.empty()) return;
  const size_t readOff = anchorChain_[anchorReadIdx_];
  const int page = pageIndexForOffset(readOff);  // 调用方已持 indexMutex_(递归锁重入安全)
  LOG_INF("TRS", "[ANCHOR] snap: readOff=%u -> precise page %d (rough was %d)", (unsigned)readOff,
          page, currentPage);
  exitAnchorReading();
  currentPage = page;
  // [2026-11-27 锚定进度落盘] 吸附即用精确页号+精确偏移落盘一次(saveProgress 走正常路径取偏移),
  //   防用户恰在吸附瞬间退出时进度仍停留在锚定粗态。
  saveProgress();
}

void TxtReaderActivity::exitAnchorReading() {
  // [2026-11-27 响应性修复] 清链会与渲染任务/主循环的链访问串行(链是 vector, clear 会改内容)。
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);
  anchorReading_ = false;
  anchorChain_.clear();
  anchorChain_.shrink_to_fit();  // 归还链内存(大书翻多页时链可达数百条)
  anchorReadIdx_ = 0;
  anchorPendingTurns_ = 0;  // 待翻页记账复位(退出锚定态后不该有残留)
}

// 【作用】分帧协作跳转入口(菜单 GO_TO / 书签跳转调用): 若分页索引已覆盖目标页(或已到 EOF), 直接定位并
//         刷新; 否则进入 rebuildPending_ 协作态, 由 loop() 的 extendIndexToJumpTarget() 按时间预算增量
//         扩展索引, 期间 render 画 "正在索引" 进度弹窗, 扩展完成后自动定位并画出目标页。彻底取代旧的
//         同步 ensurePageBuilt(page)(远跳同步建整本索引 → 分钟级阻塞 loopTask → TWDT/冻结)。
// 【入参】page —— 目标 0-based 页码(调用方已钳制为非负)。
// 【返回值】无。
void TxtReaderActivity::requestJumpToPage(int page) {
  // [2026-11-27 锚定期菜单放行] 显式跳页(GO_TO/书签)优先于锚定: 清锚定态, 让本次跳转走
  //   既有"直达/协作构建+进度弹窗"路径。不清会导致: 直达分支设置 currentPage 后 anchorReading_
  //   残留(粗页号语义/锚点链内存悬挂), 且 loop() 仍按锚定分支处理输入。
  if (anchorReading_) {
    LOG_INF("TRS", "[ANCHOR] explicit jump to p%d -> exit anchor reading (chain released)", page);
    exitAnchorReading();
    rebuildAnchorOffset_ = 0;  // 不再回到锚点目标续建, 构建目标完全交给本次跳转
  }
  // [2026-10-27] 跳转且索引未覆盖时的"按需释放 _prevFb"内存闸门阈值: largest 连续块低于此值即视为
  //   内存不足以安全构建到目标页, 先行释放 52KB 差分基准腾堆(见下方 + extendIndexToJumpTarget 兜底)。
  //   取 32KB: 正常阅读 _prevFb 占 52KB, largest 通常为 30~45KB 级, 远高于单页构建的连续需求(约 12~20KB),
  //   故绝大多数跳转不触发释放、保留差分快刷; 仅真低堆(largest<32KB)才释放。仍失败则由 extendIndexToJumpTarget 兜底重试/重启。
  static constexpr size_t kJumpMinFreeHeap = 32u * 1024u;
  // [2026-10-27 流式落盘] 覆盖判断统一走 builtIndexPages()(驻留流式态页数=SD 已落盘+缓冲, RAM 表恒空)。
  if (eofReached_ || builtIndexPages() > page) {
    // [2026-11-05 诊断·两页相同取证] 直达分支: 记录目标页/跳转前页号/已建页数(书签跳转走此分支)。
    LOG_INF("TRS", "[JUMP] direct page=%d curBefore=%d built=%d eof=%d", page, currentPage,
            builtIndexPages(), (int)eofReached_);
    // 索引已覆盖目标页(或已到 EOF): 直接跳, 无需协作。注意不能用估算 totalPages 钳制(否则会错截靠后进度)。
    currentPage = page;
    if (eofReached_ && currentPage >= totalPages) currentPage = totalPages - 1;  // 精确构建后钳制(输入过大)
    if (currentPage < 0) currentPage = 0;
    jumpReleasedBaseless_ = false;  // 直达分支未动 _prevFb, 复位标志
    requestUpdate();
    return;
  }
  // [2026-10-27 用户指令·按需释放 _prevFb] 索引未覆盖目标页, 进入分帧协作态前先判内存:
  //   内存足够(largest >= kJumpMinFreeHeap)→ 保留 _prevFb 差分, 直接协作建到目标页(差分无白闪);
  //   内存不足(largest < kJumpMinFreeHeap)→ 释放 _prevFb 腾 52KB 连续堆(置 baseless, Indexing 弹窗走全刷),
  //   再协作建到目标页。若协作构建仍因低堆 allocFailed(见 extendIndexToJumpTarget), 先尝试释放+重试,
  //   仍失败则 saveProgressTo(page) 落盘目标页 + 静默重启(type 11/12/13 重开本书), 重启后 loadProgress 回目标页。
  const size_t largestNow = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (largestNow < kJumpMinFreeHeap) {
    LOG_INF("TRS", "requestJumpToPage: low free %u < %u -> release _prevFb (52KB) for jump build to p%d",
            (unsigned)largestNow, (unsigned)kJumpMinFreeHeap, page);
    display.releasePrevFrameBuffer();  // 释放 52KB 差分基准(幂等, null 时直接返回)
    display.setBaselessMode(true);     // 协作态期间走全刷(不自动重建 _prevFb), 避免"释放→重建→又见底"振荡
    jumpReleasedBaseless_ = true;      // 标记已释放, 成功恢复后清零
  } else {
    jumpReleasedBaseless_ = false;
  }
  // [2026-10-27 扩容防爆·跳转构建闪退修复] 进入协作态前按目标页一次性预扩容: 从 520 页建到 5999 页必经
  //   vector 倍增 1040→2080→4160→8320, 8320 项扩容瞬时峰值(旧 16.6KB + 新 33.3KB ≈ 50KB)在碎片堆上
  //   new 失败 → -fno-exceptions abort(2026-10-27 跳 p5999 构建 ~87s 后实证, ELF c9335cb24)。
  //   预 reserve 后构建循环内零扩容, 根除该 abort。注意此检查必须在 _prevFb 释放决策【之后】(释放后
  //   largest 更大, reserve 更容易成功)。+64 页余量: 覆盖建完目标页后 ensurePageBuilt(+1) 的少量续建。
  //   [2026-10-27 流式落盘·边写边传] reserve 也装不下(几万页的书/极端碎片) → 先转 SD 流式驻留:
  //   RAM 索引整体落盘释放, 此后构建走 indexAppend 边写边传(RAM 恒 ~1KB), 任意页数都能建完;
  //   仅 SD 写也失败才静默重启降级(重启后 fresh 堆再试一次, 两次都失败属 SD 硬故障)。
  if (!indexOnSd_ && !ensureIndexCapacity(page + 64)) {
    if (!convertIndexToSdResident()) {
      // SD 也写不了 → 落盘目标页 + 静默重启: 重启后堆全新(largest 只会更大), 重开本书走同一条
      //   跳转路径时 reserve/convert 大概率成功 → 有限次重启即逃逸, 不会循环。
      LOG_ERR("TRS", "requestJumpToPage: capacity gate + SD convert failed for p%d -> silent reboot to target", page);
      saveProgressTo(page);  // 落盘目标页(绕过 isPageIndexReady 守卫), 重启后 loadProgress 恢复
      const uint8_t reopenType =
          static_cast<uint8_t>(activityManager.readerReopenType() + 4);  // 7/8/9 回上一级 -> 11/12/13 重开本书
      NvsStore::instance().setReopenFile(reopenType, txt->getPath());
      GUI.drawPopup(renderer, tr(STR_JUMPING));  // 自行刷屏, 明示"正在跳转"
      delay(1200);                               // 等 e-ink 物理刷新(BUSY ~0.4-0.9s)再重启, 保证提示真实上屏
      // [2026-11-02] 重启前真·黑刷已集中到 silentRestart() 内的 blackFlashBeforeRestart(), 此处删除避免双黑闪。

      silentRestart();                           // 软重启(堆全新) -> 重启后路由重开本书、loadProgress 回目标页
      return;                                    // ESP.restart 不返回, 此处仅防御性收尾
    }
    LOG_INF("TRS", "requestJumpToPage: RAM gate blocked -> converted to SD streaming index, continue build to p%d", page);
  }
  // 进入分帧协作态, 由 loop() 预算式扩展到目标页。
  jumpTargetPage_ = page;
  rebuildPending_ = true;
  lastIndexingProgressTenth_ = 0;     // [2026-10-27 每10%] 重置进度台阶, 初始 0%(入口弹窗已画出), 首次额外重绘在 10%
  lastIndexingRedrawMs_ = millis();   // [2026-11-27 时间节流] 入口帧算重绘起点, 之后每 8s 无跨档也刷一帧
  prefetchValid_ = false;  // [翻页预取 2026-10-21] 页号语义即将变化, 陈旧预载作废
  prefetchForPage_ = -1;

  requestUpdate();  // 触发一帧: render 画 "正在索引" 进度弹窗
}

bool TxtReaderActivity::isPageIndexReady(int page) const {
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);  // [2026-11-05 并发修复] 覆盖判定与构建路径串行化
  // eofReached_=true 表示索引已建到文件末尾(全部页可用); 否则只要已建页数覆盖该页即视为覆盖。
  //   [2026-10-27 流式落盘] 页数统一走 builtIndexPages(): 驻留流式态=SD 已落盘+RAM 增量缓冲,
  //   RAM 态=pageOffsets.size()(行为不变)。
  if (eofReached_) return true;
  return builtIndexPages() > page;
}

// 【作用】远跳的分帧协作索引扩展(rebuildPending_ && jumpTargetPage_>=0 时由 loop() 反复调用):
//         每次最多花 kBudgetMs 把 pageOffsets 从最后一页起点向后排版, 直到覆盖 jumpTargetPage_
//         (pageOffsets.size() > jumpTargetPage_)或到 EOF; 每次返回到 Arduino 外层循环即可喂 Task WDT,
//         从根本上消除"远跳同步 ensurePageBuilt → 分钟级阻塞 loopTask → TWDT/冻结"的问题。
//         覆盖完成/到 EOF 时置 rebuildPending_=false、jumpTargetPage_=-1, 把 currentPage 定位到目标页
//         (超出实际总页数则钳制到最后一页), 随后 requestUpdate() 画出目标页正文。
// 【入参】targetPage —— 目标 0-based 页码。
// 【返回值】无。
void TxtReaderActivity::extendIndexToJumpTarget(int targetPage) {
  if (!txt) {  // 防御: 无书兜底, 避免空引用
    rebuildPending_ = false;
    jumpTargetPage_ = -1;
    return;
  }
  // [2026-11-27 响应性修复] 用户刚有输入 → 本轮不补建(让 loop 保持 ~10ms 一轮, 按键必被采到)
  if (lastUserInputMs_ != 0 && (millis() - lastUserInputMs_) < 800u) {
    return;
  }
  // [2026-11-27 响应性修复] 等锁期间补采样按键(渲染任务可能正持锁排版 ~1.3s)
  auto lk = lockIndex(/*allowInputSampling=*/true);  // [2026-11-05 并发修复] 分帧扩索引全程持锁
  constexpr uint32_t kBudgetMs = 20;  // 与 extendIndexToAnchor 同量级(每次主循环迭代的排版预算)
  const TickType_t start = xTaskGetTickCount();
  const size_t fileSize = txt->getFileSize();
  // [2026-10-08] 已撤销"每帧重建前复位释放 _prevFb": 不再为远跳释放差分基准(见 requestJumpToPage 注释)。
  // [2026-10-23 修复] 堆碎片化 / SD 读取临时失败的标记: 这种"资源不足"绝不可当作 EOF。
  //   原实现把 loadPageAtOffset 的任意失败都置 eofReached_=true, 残缺索引会以 eof=1 落盘,
  //   下次开书 loadPageIndexCache 读回就把 totalPages 设成截断值(用户报告"总页数变小"的根因)。
  bool allocFailed = false;
  while (!eofReached_) {
    if ((xTaskGetTickCount() - start) >= pdMS_TO_TICKS(kBudgetMs)) break;  // 预算用尽, 下次 loop 继续
    const size_t offset = lastIndexOffset();  // [2026-10-27 流式落盘] RAM/SD 双形态统一取最后一条页起点
    if (offset >= fileSize) { eofReached_ = true; break; }  // 真 EOF: 已越过文件尾, 合法收尾
    std::vector<std::string> tempLines;
    size_t nextOffset = offset;
    // 作用: loadPageAtOffset(offset, outLines, nextOffset) -> bool: 从 offset 起排版一页,
    //   下一页起点写入 nextOffset; true=成功推进一页, false=失败。失败来源二选一:
    //   ①offset>=fileSize(上方已拦截, 此处不会触发); ②offset<fileSize 时 malloc(chunkSize+1)
    //   因堆碎片化失败 或 SD 读取失败 —— 属"临时资源不足", 绝非真 EOF, 不得置 eofReached_。
    if (!loadPageAtOffset(offset, tempLines, nextOffset, /*allowInputSampling=*/true)) {
      allocFailed = true;  // 仅标记中止, 不当 EOF
      break;
    }
    // [2026-11-27 v2 书页快照·零成本版] 刚排完的这一页, 行就在 tempLines 里 —— 直接取前几行
    //   作索引界面预览(零额外排版、零额外分配; 旧实现会再做一次整页排版, 2026-11-27 真机
    //   就是那样把堆压到 largest=3.9KB → 全屏豆腐)。堆不足时 captureIndexPreview 内部自行放弃。
    captureIndexPreview(tempLines);
    if (nextOffset <= offset) {  // 无进展, 防死循环(真实内容结束, 视为 EOF)
      eofReached_ = true;
      break;
    }
    indexAppend(nextOffset);  // [2026-10-27 流式落盘] 驻留态进 1KB 增量缓冲, 满 256 页自动批量写 SD
    if (builtIndexPages() % 20 == 0) {
      vTaskDelay(1);         // 周期性让出 CPU, 保持系统响应
      resetTaskWatchdogIfSubscribed();  // [2026-09-18 修正] 改用项目封装: 仅当前任务已订阅 TWDT 才喂(本函数在 loop 协作态内运行于 loopTask, 此处真正生效; render 路径内则为静默 no-op)
    }
    if (builtIndexPages() > targetPage) break;  // 已覆盖目标页, 该页偏移必已算好
  }
  // [2026-10-27 用户指令·每 10% 刷新进度] 本次预算循环累计构建后, 按"已建页数 / 目标页"算进度百分比,
  //   每跨过一个 10% 台阶(10%→20%→...→100%)就 requestUpdate 重绘一次索引进度弹窗(builtPages 实时增长),
  //   让用户看到进度在推进, 而非只在完成时更新一次。lastIndexingProgressTenth_ 记录已刷新到的最高台阶,
  //   仅在跨新台阶时触发 → 整次索引最多 ~10 次额外重绘, 不拖慢构建、不白闪过频(白刷仅首帧一次, 见 render 分支)。
  //   分母用 targetPage+1(构建目标即目标页): 完成时 pct=100、tenth=10, 与"跳转成功"自然对齐。
  // [2026-11-27 时间节流] 10% 台阶在大目标页时太稀疏(4333 页的 10%≈433 页, 慢速区 ~60s/档,
  //   弹窗数字长时间不动像卡死): 追加"距上次重绘 ≥8s"时间触发, 双条件任一满足即重绘。
  //   时间触发帧里 pct/tenth 可能没跨档, 但 builtPages 已增长 → 弹窗数字照样刷新; 每次触发
  //   (不论哪种)都刷新时间戳, 保证间隔从最近一次重绘算起。lastIndexingRedrawMs_==0 兜底:
  //   未初始化路径(直接进 extendIndexToJumpTarget)首帧也触发一次, 避免起点缺失。
  if (targetPage >= 0) {
    const int denom = targetPage + 1;
    int pct = builtIndexPages() * 100 / denom;  // [2026-10-27 流式落盘] 驻留态页数=SD 已落盘+缓冲
    if (pct > 100) pct = 100;  // EOF 早于目标页(文件比目标短)时收敛, 不越界
    const int tenth = pct / 10;
    const bool timeDue = (lastIndexingRedrawMs_ == 0) ||
                         (millis() - lastIndexingRedrawMs_) >= 8000u;
    if (tenth > lastIndexingProgressTenth_ || timeDue) {
      if (tenth > lastIndexingProgressTenth_) lastIndexingProgressTenth_ = tenth;
      lastIndexingRedrawMs_ = millis();
      // [2026-11-27 v2 书页快照] 预览内容已由构建循环内的 captureIndexPreview(tempLines) 就地
      //   更新(零额外排版), 此处只负责触发一帧重绘(进度数字+预览+进度条刷新)。
      requestUpdate();  // 触发一帧: render 重画"正在索引"界面(进度数字+预览内容+进度条刷新)
    }
  }
  // 收尾: 目标页已覆盖 / 到真 EOF / 分配失败(退化为已建索引末页)→ 结束协作态流程
  if (eofReached_ || allocFailed || builtIndexPages() > targetPage) {
    if (eofReached_) {
      const int newTotal = builtIndexPages();
      if (newTotal != totalPages) totalPages = newTotal;  // 仅真 EOF 才覆盖总页数(精确值)
    } else {
      // [2026-10-30 上探跟随] 跳页目标远于估算值: 已建页数超过估算, 总页数上浮,
      //   防止 "当前页 > 总页数"(同正向翻页的上探逻辑)。
      const int built = builtIndexPages();
      const int shown = built > estimatedTotalPages_ ? built : estimatedTotalPages_;
      if (shown != totalPages) totalPages = shown;
    }
    if (allocFailed) {
      // [2026-10-27 用户指令·按需释放 _prevFb] 协作构建中途 OOM/SD 失败的两级兜兜:
      //   ① 尚未释放过 _prevFb → 释放 52KB 腾堆, 保留协作态, 下帧 loop 从 pageOffsets.back() 续建(不回退),
      //     给"释放后堆恢复"一次机会;
      //   ② 已释放过仍失败(已无内存可腾)→ 落盘目标页 + 静默重启(type 11/12/13 重开本书),
      //     重启后 loadProgress 读回目标页, render 重新进入协作态续建到该页(堆全新, 成功率大增)。
      if (!jumpReleasedBaseless_) {
        LOG_ERR("TRS", "Jump index allocFailed (heap low) -> release _prevFb (52KB) and retry build to p%d", targetPage);
        display.releasePrevFrameBuffer();  // 释放 52KB(幂等, 已为 null 时直接返回)
        display.setBaselessMode(true);    // 续建期间全刷, 不自动重建基准(防"释放→重建→又见底"振荡)
        jumpReleasedBaseless_ = true;
        savePageIndexCache();             // 落部分缓存(下次可从该点续建)
        rebuildPending_ = true;           // 保留协作态, 下帧 loop 继续
        jumpTargetPage_ = targetPage;     // 目标不变
        requestUpdate();                  // 触发下一帧续建(Indexing 弹窗继续)
        return;                          // 本帧中止, 等 loop 下一轮预算
      }
      // 已释放仍失败: 内存确实拿不回 → 静默重启回目标页(与"开书失败重开"共用 type 11/12/13 路由 + 防循环预算)
      LOG_ERR("TRS", "Jump index allocFailed even after _prevFb release -> silent reboot to target p%d", targetPage);
      saveProgressTo(targetPage);  // 落盘目标页(绕过 isPageIndexReady 守卫, 索引未建好也能记), 重启后 loadProgress 恢复
      const uint8_t reopenType =
          static_cast<uint8_t>(activityManager.readerReopenType() + 4);  // 7/8/9 回上一级 -> 11/12/13 重开本书
      NvsStore::instance().setReopenFile(reopenType, txt->getPath());
      GUI.drawPopup(renderer, tr(STR_JUMPING));  // 自行刷屏, 明示"正在跳转"
      delay(1200);                               // 等 e-ink 物理刷新(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏
      // [2026-11-02] 重启前真·黑刷已集中到 silentRestart() 内的 blackFlashBeforeRestart(), 此处删除避免双黑闪。

      silentRestart();                           // 软重启(堆全新)-> 重启后路由重开本书、loadProgress 回目标页
      return;                                   // ESP.restart 不返回, 此处仅防御性收尾
    }
    // [2026-09-18] 无论是否到 EOF 都落盘已建索引: 部分构建(停在中间页)也能缓存, 下次打开秒开;
    //   eofReached_ 标志已随缓存写入, 恢复时为"未到 EOF"续建态, 不会误判为整本(见 loadPageIndexCache)。
    savePageIndexCache();
    // [2026-10-27] 若本次跳转曾释放 _prevFb 腾堆, 构建成功后在此尝试恢复 52KB 差分基准(正常差分无白闪)。
    //   [2026-10-27 用户指令·恢复失败→静默重启] 恢复失败(堆碎片, largest<52KB 连续块要不回; 10-27 log 实证:
    //   跳转后每页翻页都 "_prevFb unavailable, degrade to baseless FULL refresh" ~600ms 白闪) → 不再接受
    //   baseless 降级, 改为静默重启回目标页: 索引已落盘(上方 savePageIndexCache), 落盘目标页 progress +
    //   type 11/12/13 重开本书 → 重启后命中索引缓存秒开目标页 + 堆全新 _prevFb 必然恢复 → 翻页回到差分快刷。
    //   (allocFailed 路径的 ① 释放重试阶段不受影响; 此处只管"构建成功但基准收不回"。)
    if (jumpReleasedBaseless_) {
      display.setBaselessMode(false);  // 先清标志, 再尝试重建
      if (display.ensurePrevFrameBuffer()) {
        jumpReleasedBaseless_ = false;  // 恢复成功, 复位标志
      } else {
        // 恢复失败 → 静默重启回目标页(与 allocFailed 二级兜底同款: saveProgressTo + reopenType+4 + 弹窗 + 重启)
        LOG_ERR("TRS", "jump done but _prevFb restore failed (largest<52KB) -> silent reboot to target p%d", targetPage);
        saveProgressTo(targetPage);  // 落盘目标页(此刻 currentPage 尚未定位到 targetPage, 必须显式传 targetPage)
        const uint8_t reopenType =
            static_cast<uint8_t>(activityManager.readerReopenType() + 4);  // 7/8/9 回上一级 -> 11/12/13 重开本书
        NvsStore::instance().setReopenFile(reopenType, txt->getPath());
        GUI.drawPopup(renderer, tr(STR_JUMPING));  // 自行刷屏, 明示"正在跳转"
        delay(1200);                               // 等 e-ink 物理刷新(BUSY ~0.4-0.9s)再重启, 保证提示真实上屏
        // [2026-11-02] 重启前真·黑刷已集中到 silentRestart() 内的 blackFlashBeforeRestart(), 此处删除避免双黑闪。

        silentRestart();                           // 软重启(堆全新) -> 重启后路由重开本书、loadProgress 回目标页
        return;                                    // ESP.restart 不返回, 此处仅防御性收尾
      }
    }
    rebuildPending_ = false;
    jumpTargetPage_ = -1;
    // 目标页定位: 真 EOF→超出钳到末页; 正常覆盖目标页→直接定位到目标页。
    currentPage = targetPage;
    if (eofReached_ && currentPage >= totalPages) currentPage = totalPages - 1;
    if (currentPage < 0) currentPage = 0;
    // [2026-10-23 诊断] 抓 Go To 的 +1: 确认收尾后的最终 currentPage 与 targetPage / 索引 size 是否一致。
    //   若此处 currentPage 已比 targetPage 大 1, 说明 +1 发生在 requestJumpToPage 之前的输入/换算环节;
    //   若此处正确(=targetPage)但显示仍 134, 则 +1 在 render 之前的某处(可对照上方 GO_TO log 的 pr.page)。
    LOG_INF("TRS", "jump done: targetPage=%d currentPage=%d size=%d sd=%d allocFailed=%d",
            targetPage, currentPage, builtIndexPages(), (int)indexOnSd_, (int)allocFailed);
    requestUpdate();  // 画目标页正文
  }
}

bool TxtReaderActivity::pageOffsetAt(int page, size_t& out) const {
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);  // [2026-11-05 并发修复] 页起点读取与构建/复位路径串行化
  // 【作用】[2026-10-26 索引 SD 驻留] 统一取页起点: RAM 模式直取 pageOffsets[page];
  //         驻留模式每调用独立 open → seekSet(indexOffsetsStart_ + page*4) → read 4B LE → close。
  //         不保留共享 HalFile 成员: render 与 loopTask 并发(2026-10-24 UAF 取证已证并行), 共享句柄的
  //         seek/read 位置会被互相踩; 每次独立开文件则互不干扰(与 loadPageAtOffset 每页读 SD 同风险面)。
  //         开销: SdFat 打开+定位+读 4B ≈ 毫秒级, 远小于每页 8KB 正文读, 翻页路径无感。
  // 【入参】page — 0-based 页号; out — 成功时写入页起点字节偏移。
  // 【返回值】bool — true=成功; false=页号非法 / SD 打开或读写失败 / RAM 态索引未覆盖该页。
  if (page < 0) return false;
  if (indexOnSd_) {
    // [2026-10-27 流式落盘] 增量缓冲中段(尚未 flush 的页): 直接从 sdAppendBuf_ 取,
    //   落盘页(页号 < sdIndexPages_)才走 SD 直读。缓冲是刚建好的页, RAM 命中零延迟。
    if (page >= sdIndexPages_) {
      const size_t idx = static_cast<size_t>(page) - static_cast<size_t>(sdIndexPages_);
      if (idx >= sdAppendBuf_.size()) return false;  // 超出已建范围(调用方应先过 isPageIndexReady)
      out = sdAppendBuf_[idx];
      return true;
    }
    HalFile f;
    if (!Storage.openFileForRead("TRS", txt->getCachePath() + "/index.bin", f)) {
      LOG_ERR("TRS", "pageOffsetAt: open index.bin failed (page %d)", page);
      return false;
    }
    uint32_t v = 0;
    // 作用: seekSet(pos) —— 把文件读写位置移到第 page 条记录(4B LE 定长, 相对偏移表起始 indexOffsetsStart_);
    //       read(&v, 4) —— 读 4 字节小端页起点。任一失败即 SD 瞬时错误, 上层按"本帧放弃/回落同步"处理。
    if (!f.seekSet(indexOffsetsStart_ + static_cast<size_t>(page) * sizeof(uint32_t)) ||
        f.read(&v, sizeof(uint32_t)) != static_cast<int>(sizeof(uint32_t))) {
      LOG_ERR("TRS", "pageOffsetAt: seek/read failed (page %d)", page);
      return false;
    }
    out = v;
    return true;
  }
  if (static_cast<int>(pageOffsets.size()) <= page) return false;
  out = pageOffsets[page];
  return true;
}

int TxtReaderActivity::pageIndexForOffset(size_t offset) {
  std::lock_guard<std::recursive_mutex> lk(indexMutex_);  // [2026-11-05 并发修复] 二分反查与构建/复位路径串行化
  // [2026-10-26 驻留] 驻留态走 SD 二分: log2(总页数)≈13 次 4B 直读(书签反查/锚点定位等低频路径, 开销无感)。
  //   [2026-10-27 流式落盘] 二分上界改用 builtIndexPages()-1: 部分驻留索引构建中 totalPages 是估算值
  //   (可能大于已建页数), 用它做上界会读越界记录(pageOffsetAt 返回 false 也有兜底, 但反查会失准)。
  if (indexOnSd_) {
    int lo = 0;
    int hi = builtIndexPages() - 1;
    int ans = 0;
    while (lo <= hi) {
      const int mid = (lo + hi) / 2;
      size_t v = 0;
      if (!pageOffsetAt(mid, v)) break;  // SD 瞬时错误: 返回已得的安全下界
      if (v <= offset) {
        ans = mid;
        lo = mid + 1;
      } else {
        hi = mid - 1;
      }
    }
    return ans;
  }
  if (pageOffsets.empty()) return 0;
  // 二分找最大的 i 使 pageOffsets[i] <= offset(即"该偏移落在第 i 页起点或之后")
  int lo = 0;
  int hi = static_cast<int>(pageOffsets.size()) - 1;
  int ans = 0;
  while (lo <= hi) {
    const int mid = (lo + hi) / 2;
    if (pageOffsets[mid] <= offset) {
      ans = mid;
      lo = mid + 1;
    } else {
      hi = mid - 1;
    }
  }
  return ans;
}

void TxtReaderActivity::showToast(const char* msg, bool indexStyle) {
  toastMsg_ = msg;
  toastIndexStyle_ = indexStyle;  // 记录本次提示的样式(大白卡/小 toast), render 时按此选择绘制函数
  toastUntilMs_ = millis() + 2000;
  requestUpdate();
}

uint32_t TxtReaderActivity::autoTurnIntervalMs() const {
  // autoTurnOption_ 为间隔秒数(2..60); 转为毫秒间隔。0 或越界 → 0(不自动翻页)。
  if (autoTurnOption_ == 0 || autoTurnOption_ > 60) return 0;
  return static_cast<uint32_t>(autoTurnOption_) * 1000UL;
}

uint32_t TxtReaderActivity::loadReadingSeconds() const {
  if (!txt) return 0;
  const std::string path = txt->getCachePath() + "/reading_time.bin";
  HalFile f;
  // 作用: Storage.openFileForRead(tag, path, HalFile&) —— 以只读打开 SD 文件; 不存在返回 false。
  if (Storage.openFileForRead("TRS", path.c_str(), f)) {
    uint8_t data[4] = {0, 0, 0, 0};
    if (f.read(data, 4) == 4) {
      f.close();
      // 4 字节小端: byte0=LSB ... byte3=MSB
      return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
             (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
    }
    f.close();
  }
  return 0;
}

void TxtReaderActivity::saveReadingSeconds(uint32_t totalSeconds) {
  if (!txt) return;
  const std::string path = txt->getCachePath() + "/reading_time.bin";
  HalFile f;
  // 作用: Storage.openFileForWrite(tag, path, HalFile&) —— 以覆盖写打开 SD 文件(不存在则创建)。
  if (!Storage.openFileForWrite("TRS", path.c_str(), f)) {
    LOG_ERR("TRS", "Failed to open reading_time.bin for write");
    return;
  }
  const uint8_t data[4] = {static_cast<uint8_t>(totalSeconds & 0xFF),
                            static_cast<uint8_t>((totalSeconds >> 8) & 0xFF),
                            static_cast<uint8_t>((totalSeconds >> 16) & 0xFF),
                            static_cast<uint8_t>((totalSeconds >> 24) & 0xFF)};
  if (f.write(data, 4) != 4) {
    LOG_ERR("TRS", "Failed to write reading_time.bin");
  }
  f.close();
}
