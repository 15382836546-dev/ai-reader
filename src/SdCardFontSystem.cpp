#include "SdCardFontSystem.h"

#include <GfxRenderer.h>
// [2026-10-09] HalStorage.h -> 宏 Storage(=HalStorage::getInstance(), 见 HalStorage.h:59)、
//   HalStorage::ready() -> bool const（HalStorage.h:17，true=SD 卡已挂载且可读）、HalFile。
//   本文件只用到 Storage.ready() 做"卡是否就绪"闸门判断，不读写文件。
#include <HalStorage.h>
#include <Logging.h>
#include <SdCardFont.h>  // [2026-11-11 空闲全卸载] SdCardFont::saveAdvanceCache / reapTombstonesForce

#include <iterator>

#include "CrossPointSettings.h"
#include "ReaderFontSizes.h"
#include "fontIds.h"
#include "uiTypography.h"  // [2026-11-26] kUiOnlyPointSize: 界面唯一字号档(语义常量)

#include <I18n.h>

#include <cctype>
#include <cstring>

namespace {

// [2026-11-25 字号解锁·返工] 旧实现无条件把 fontPointSize 强制回 DEFAULT(字号钉死时代遗留,
//   注释里的"16"实为现行 DEFAULT=14), 而 ensureLoaded 每次都会调它 —— 阅读菜单文字设置面板
//   选的字号在换装成功的下一瞬就被悄悄打回 14 并落盘(真机日志取证: 选 16 → "Reloading
//   龙藏体: size 14 -> 16" → 紧随 writeDocToNvs 把值改回 14, 面板"已选择"标记弹回 14,
//   用户视角 = 12/14/16/18 全都选不中)。恢复真吸附语义: 仅当"传入的家族实际可用字号"与
//   设置值不同且有效时才吸附 —— 历史漂移防护已由 fromJson clamp[12,18] + 渲染端
//   snapToNearestPointSize 双层兜底, 不再需要钉死。
// 【入参】availablePointSize —— 家族/内置字号集实际可用的字号(0 = 无可用字号, 不动设置)。
// 【返回值】无。
void snapFontPointSizeTo(const uint8_t availablePointSize) {
  if (availablePointSize == 0) return;                                   // 无可用字号(异常), 不动设置
  // [2026-11-26 本书样式] 本书覆盖态: 字号吸附写进本书记录(RAM), 不动全局、不落盘 ——
  //   否则读本书会把全局字号吸附成本书家族的实际字号, 全局设置被本书污染。
  if (SETTINGS.bookStyle.active) {
    SETTINGS.bookStyle.fontPointSize = availablePointSize;
    return;
  }
  if (SETTINGS.fontPointSize == availablePointSize) return;              // 已一致, 零写入
  SETTINGS.fontPointSize = availablePointSize;
  SETTINGS.saveToFile();                                                 // 吸附结果落盘, 防下次开机漂移
}

// Built-in UI fonts and their physical point sizes (at 150 DPI, matching the
// SD-font converter). Each is paired with a same-size SD fallback so CJK UI
// text matches the surrounding Latin. See SdCardFontSystem::setupUiFallbacks.
struct UiFontSize {
  int fontId;
  uint8_t pointSize;
};
// 【不变量·改 UI 字号时必须维护】本表必须覆盖 fontIds.h 里【每一个】会用 tr() 文案绘字的
//   字号 —— 漏一个, 该字号下的中文在"插了 SD 卡 CJK 字体"的设备上就落到老固件闪存字体的
//   14pt(SD 路径不覆盖它), 与周围拉丁字母不同族; 若闪存也没注册回退, 更会直接变替换框。
// 【2026-09-11 补】此前本表漏了 NOTOSERIF_14_FONT_ID —— 正是 PhonePushActivity 中间那行
//   提示词/错误文案用的字号, 用户实测该处显示"黑菱形中间问号"(U+FFFD 替换字形)。
// 【RAM 代价说明】setupUiFallbacks 会把 pointSize 向上钳到 kMinCjkPointSize(14) 再取字体,
//   且 SdCardFontManager::loadFamilyExtraSize 按 size 去重复用已载入的字体
//   (见 lib/EpdFont/SdCardFontManager.cpp:88-92)。因此下表所有【钳后为 14】的条目
//   (UI_12 12→14 / NOTOSANS_12 →14 / NOTOSERIF_12 →14 / NOTOSANS_14 / NOTOSERIF_14)
//   均【零额外 RAM】。
//   而 18pt 两条(NOTOSANS_18 / NOTOSERIF_18)会真正新载入一个 18pt 字体文件,
//   是额外交付的 DRAM, 故【有意暂不登记】: 这两处中文暂时沿用闪存 14pt CJK(可读但略小)。
//   如后续确认 SD 家族带 18pt 且 DRAM 有余, 再补这两条即可。
// [2026-11-26 用户指令"UI 标题统一 14pt"] 16pt 两条(NOTOSANS_16/NOTOSERIF_16)已【移除】:
//   UI 界面层已无任何 16pt 用字(标题统一槽 uiTypography.h kUiTitleFontId = 14pt; 弹窗本来
//   就是 14; 状态栏/按键提示是 12 槽), 16pt 只剩"正文内容"用途(阅读字号=16 的正文、
//   PDF 内容按 CSS px 选字号), 那两处走【阅读器路径的读字号实例】(loadFamily 按生效字号
//   装主实例), 与本兜底表无关 → 不必为 UI 再多驻留一个 16pt 实例(≈9KB)。
//   16pt 槽位的中文仍有字形: main.cpp 的 flash 烘焙 CJK 链已把 NOTOSANS_16/
//   NOTOSERIF_16 登记到 flash 中文(778 字集), 只是不走 SD 全量字库。
constexpr UiFontSize kUiFontSizes[] = {
    {UI_12_FONT_ID, 12},
    // 12pt 无独立 CJK 档, 钳到 14 复用 —— 补上以覆盖 NOTOSANS_12/NOTOSERIF_12 的用字。
    {NOTOSANS_12_FONT_ID, 12},
    {NOTOSERIF_12_FONT_ID, 12},
    // 14pt 是书库标题(LyraTheme 的 NOTOSANS_14)、正文字号(NOTOSERIF_14, 如 PhonePush
    //   中间提示词/ERROR 文案)与弹窗标题(NOTOSANS_14)的实际用字, 不进这张表的话这些
    //   位置的中文就没有 SD 回退。
    {NOTOSANS_14_FONT_ID, 14},
    {NOTOSERIF_14_FONT_ID, 14},  // ← 2026-09-11 补: 此前漏登记, PhonePush 中间提示词变替换框
};

// CJK 回退字形的下限字号。
// 【作用】setupUiFallbacks() 取字形前用它把 UI 原字号向上钳一次 —— 12pt
//        的汉字按 2bpp 量化后笔画会粘连成墨块, 根本读不出来, 宁可让小号 UI
//        里的汉字比周围拉丁字母高一档(溢出由各处 truncatedText() 兜住)。
//        (注: 原 8pt/10pt 两档已移除并统一改用 12pt, 见上方 kUiFontSizes)
// 【取值】14: 与 sizes: [14,16,18] 的最小档一致, 保证钳完之后一定有对应字形文件。
//        改这个值必须同步改 sd-fonts.yaml 里 CJK 家族的 sizes, 否则取不到字形。
//
// [2026-11-17 preview-only 例外] 仅 -DE39P1_PREVIEW_CJK_12=1 的 [env:e39p1_preview]
//   放开到 12(用户手动把 NotoSansSC_12.cpfont 放进 /.fonts/NotoSansSC/ 后生效);
//   其它 env 没有这个宏, 下面走 #else 的 14, 行为与改动前逐字节一致。
#ifdef E39P1_PREVIEW_CJK_12
constexpr uint8_t kMinCjkPointSize = 12;
#else
constexpr uint8_t kMinCjkPointSize = 14;
#endif

// [2026-11-26 阅读字号按需装卸] home/开机场景只驻留这一个 UI 尺寸的 SD 实例。
//   该尺寸 = 界面唯一字号档 kUiOnlyPointSize(uiTypography.h) = 所有 UI 小字档
//   (UI_12/NOTOSANS_12/NOTOSERIF_12)钳制后的实际尺寸(kMinCjkPointSize=14), 也是书库标题
//   (NOTOSANS_14)与正文提示词(NOTOSERIF_14)的尺寸 → 一份实例覆盖全部 14 及以下档位。
//   【为什么这里引用常量而不是写死 14】用户指令"不要单独拿 14pt 判断, 要拿界面用的字号
//   比较是否一致" —— 界面字号档变了(比如改 16), 本处必须跟着变, 否则 home 装出来的
//   实例与界面实际用的字号对不上, fallback 登记会错位(advance 口径不一致 → 逐字错位)。
//   16pt 档(弹窗大标题)由 flash 烘焙 CJK 兜底(main.cpp kCjkFallbackHostFontIds), 不占 SD 实例。

// [2026-11-25 回首页回装] 实现。见头文件 needsHomeReload() 说明。
//   SETTINGS.sdFontFamilyName 由用户设置("我的字体"/字号选择)写入, 卸载路径
//   (unloadForIdle)不动它; manager_.loadedCount()==0 即"全卸载后未回装"。
//   两条件同时成立才需要补装 —— 未配置字族的设备恒 false, 永远不碰 SD。
bool SdCardFontSystem::needsHomeReload() const {
  return SETTINGS.sdFontFamilyName[0] != '\0' && manager_.loadedCount() == 0;
}

// Case-insensitive substring match for ASCII tokens inside a family name.
bool nameContainsToken(const std::string& name, const char* token) {
  const size_t tokenLen = strlen(token);
  if (tokenLen == 0 || name.size() < tokenLen) return false;
  for (size_t i = 0; i <= name.size() - tokenLen; ++i) {
    if (std::equal(token, token + tokenLen, name.c_str() + i,
                   [](char a, char b) {
                     return std::tolower(static_cast<unsigned char>(a)) ==
                            std::tolower(static_cast<unsigned char>(b));
                   })) {
      return true;
    }
  }
  return false;
}

// Score a discovered family by how well its name matches the current UI language.
// Families built from this project's CJK presets (NotoSansSC / NotoSansJP / NotoSansCJK)
// contain clear language markers, so name-based selection is sufficient and avoids
// the expensive load/unload probing that would disturb the Flash CJK UI fallback.
// [2026-10-26] 日文已移除(Language 枚举无 JP), flash CJK 回退恒为 SC 字体 →
//   评分与界面语言解耦, 一律 SC > CJK > JP/TC/KR; 保留这些标记的降级评分
//   以兼容 SD 卡上的旧字体包(选不中最合适的也只是排序靠后, 不会崩)。
int cjkFamilyPreferenceScore(const SdCardFontFamilyInfo& family, uint8_t language) {
  // [2026-10-26~2026-11] 日文移除后评分不再依赖语言, 恒 SC 优先。
  // [2026-12-02] e39p1_jan(日本版)恢复日文: 恢复按设备语言选族 —— 设备语言为日语时
  //   JP 字库升为最高优先(SC/JP 互换), SD 卡同时有 SC+JP 字库的日本用户开机自动选族
  //   才会命中 NotoSansJP(2026-10-26 前原版逻辑, 见 git 历史 c4d5424^)。
  //   宏门控: 非 jan env isJp 恒 false, 评分路径与 1.3.6 完全一致(编译器直接常量折叠)。
#if defined(CROSSPOINT_ENABLE_JA)
  const bool isJp = (language == static_cast<uint8_t>(Language::JP));
#else
  const bool isJp = false;  // 语言恒非日语: 与 2026-10-26 后版本行为逐分支一致
#endif  // CROSSPOINT_ENABLE_JA
  const bool hasJp = nameContainsToken(family.name, "jp") || nameContainsToken(family.name, "japanese");
  const bool hasSc = nameContainsToken(family.name, "sc") || nameContainsToken(family.name, "chinese");
  const bool hasCjk = nameContainsToken(family.name, "cjk");
  const bool hasTc = nameContainsToken(family.name, "tc");
  const bool hasKr = nameContainsToken(family.name, "kr") || nameContainsToken(family.name, "korean");

  if (isJp && hasJp) return 3;
  if (!isJp && hasSc) return 3;
  if (hasCjk) return 2;
  if (isJp && hasSc) return 1;
  if (!isJp && hasJp) return 1;
  if (hasTc || hasKr) return 1;
  return 0;
}

}  // namespace

void SdCardFontSystem::begin(GfxRenderer& renderer) {
  // [2026-10-09] SD 就绪闸门 —— 作用: Storage.ready() -> bool（HalStorage.h:17，const 方法）。
  //   【为什么需要这道闸门】开机阶段 main.cpp 的 setupFonts()(:799) 无条件调用本函数，而 boot 明确把
  //   SD 挂载推迟到 HomeActivity 的后台轮询（开机日志 "SD mount deferred to HomeActivity background
  //   poll"）。也就是说这一次调用必然落在"卡还没挂上"的窗口里：discover() 扫 /.fonts 与 /fonts 两个根
  //   都会因 Storage.open() 失败而各打一条 "Fonts directory not found"（实测 t≈435ms），纯属误导。
  //   加闸门后这一次安静跳过，真正的扫描交给 HomeActivity.cpp:137 挂载成功后的那次 begin()。
  const bool sdReady = Storage.ready();
  if (sdReady) {
    registry_.discover();
    // [2026-11-23 原地激活] 把设置里记录的 .font/.cpfont 绝对路径(sdFontFamilyPath)以虚拟家族
    //   注入注册表 —— 文件留在 SD 任意目录, 不要求在受管 /fonts 下。受管同名家族已存在时
    //   注入自动跳过(受管优先); 文件已被删除时注入失败, 下方 findFamily 找不到 →
    //   clearSdFontFamily() 成对清掉名字+路径, 自愈回落到自动选家族。
    registry_.injectFamilyFromPath(SETTINGS.sdFontFamilyName, SETTINGS.sdFontFamilyPath);
    fontsDiscovered_ = true;  // [2026-11-11] 真正扫描过才置位: 供 HomeActivity 兜底检查(区分被 SD 闸门跳过的 begin)
  } else {
    LOG_DBG("SDFS", "SD not mounted — skip font discovery (re-scanned after on-demand mount)");
  }

  // Register this system as the SD font ID resolver in settings.
  // Uses a static trampoline since CrossPointSettings stores a plain function pointer.
  // 【无条件执行】这只是往 SETTINGS 里登记一个纯函数指针，不依赖卡是否挂载；若被上面的闸门一并跳过，
  //   设置项里的 SD 字体 ID 将永远解析不出来（故必须放在闸门之后、早退之前）。
  SETTINGS.sdFontIdResolver = [](void* ctx, const char* familyName, uint8_t pointSize) -> int {
    return static_cast<SdCardFontSystem*>(ctx)->resolveFontId(familyName, pointSize);
  };
  SETTINGS.sdFontResolverCtx = this;

  // 卡未挂载：registry_ 为空，此时既不可能按名加载，也【绝不能】因为 findFamily() 找不到就
  //   clearSdFontFamily() —— 旧代码正是这条路（findFamily 失败 → 打 "SD font family not found on
  //   card" → clearSdFontFamily()），结果每次开机都会把用户上次选好的 SD 字体抹掉，等卡挂上时
  //   已经用不回来（只能退到"自动挑一个 CJK 字体"分支，非 CJK 字体的选择就永久丢失）。
  //   这里保留 SETTINGS.sdFontFamilyName 原样，等挂载后那次 begin() 再真正按名加载。
  if (!sdReady) {
    if (SETTINGS.sdFontFamilyName[0] != '\0') {
      LOG_DBG("SDFS", "SD font '%s' kept pending until card mounts", SETTINGS.sdFontFamilyName);
    }
    LOG_DBG("SDFS", "SD font system deferred (0 families discovered)");
    return;
  }

  // If user has a saved SD font selection, load it
  if (SETTINGS.sdFontFamilyName[0] != '\0') {
    const auto* family = registry_.findFamily(SETTINGS.sdFontFamilyName);
    if (family) {
      // [2026-11-26 阅读字号按需装卸] 只装 14pt【单实例】, 不装读字号实例、不装 16pt。
      //   begin() 的调用点全是"开机 / 回首页"场景(main.cpp setupFonts + HomeActivity 的
      //   SD 挂载补装), 这些场景不显示正文 —— 读字号实例与 16pt 实例是纯白载。
      //   真机实测(DRAM 300.6KB): 三实例 largest 59.9KB / 两实例 67.9KB / 单实例 ≈78KB。
      //   【为什么不用"先全量再卸掉"】实测失败: 卸载走墓碑机制(2s 宽限)且反复卸装与渲染
      //   任务交织 → 堆碎片化(largest 59.9→30.9KB)+ loop 卡顿 1.5s。故"从一开始就不装"。
      //   进书时阅读器 onEnter 的 ensureLoaded() 按生效字号全量升级(读字号实例 + 兜底)。
      if (loadUiOnlyInstance(renderer, *family, kUiOnlyPointSize)) {
        LOG_DBG("SDFS", "Loaded SD card font family (UI-only %u pt): %s", kUiOnlyPointSize,
                SETTINGS.sdFontFamilyName);
      } else {
        LOG_ERR("SDFS", "Failed to load SD font family: %s (clearing)", SETTINGS.sdFontFamilyName);
        SETTINGS.clearSdFontFamily();
      }
    } else {
      LOG_DBG("SDFS", "SD font family not found on card: %s (clearing)", SETTINGS.sdFontFamilyName);
      SETTINGS.clearSdFontFamily();
    }
  }

  // If no saved selection, auto-select the best CJK-capable family discovered
  // on the SD card. This lets a freshly prepared SD card work immediately for
  // Chinese/Japanese books without requiring a manual Settings -> Font step.
  if (SETTINGS.sdFontFamilyName[0] == '\0' && registry_.getFamilyCount() > 0) {
    const SdCardFontFamilyInfo* best = nullptr;
    int bestScore = 0;
    for (const auto& family : registry_.getFamilies()) {
      const int score = cjkFamilyPreferenceScore(family, SETTINGS.language);
      if (score > bestScore) {
        best = &family;
        bestScore = score;
      }
    }
    if (best) {
      if (loadUiOnlyInstance(renderer, *best, kUiOnlyPointSize)) {
        snprintf(SETTINGS.sdFontFamilyName, sizeof(SETTINGS.sdFontFamilyName), "%s", best->name.c_str());
        // [2026-11-13 方案 A 配套] 自动选中的 CJK 家族必须落盘, 否则下次开机 fromJson 读回空串:
        //   原实现只改内存, 而紧随其后的 snapFontPointSizeTo() 在默认 16pt 时零写入(见 :35-37 早退),
        //   于是形成"卡上明明有中文字体、NVS 里却没有 sdFontFamilyName"的窗口。
        //   main.cpp 的 Wi-Fi(18) 静默重启分支用本字段做"是否值得按需挂载 SD"的前置闸门,
        //   不落盘就会漏掉"从未在设置页手动选过字体、全靠自动选"的设备(中文 SSID 仍缺字)。
        // 作用: SETTINGS.saveToFile() -> void —— 序列化 CrossPointSettings(含非空 sdFontFamilyName)
        //   写入 NVS; 仅在"首次自动选中"这条路径触发一次, 之后本字段非空不再进本分支, 无重复写。
        SETTINGS.saveToFile();
        LOG_DBG("SDFS", "Auto-selected SD CJK font family: %s", SETTINGS.sdFontFamilyName);
      } else {
        LOG_ERR("SDFS", "Auto-selected family failed to load: %s", best->name.c_str());
      }
    }
  }

  LOG_DBG("SDFS", "SD font system ready (%d families discovered)", registry_.getFamilyCount());
}

// [UI-only 精简加载·2026-11-24] 实现。详见头文件 beginUiOnly() 的说明。
// 【与 begin() 的三点差别】① 只装 UI 需要的 14pt 一个实例(begin 装 reader+14+16 ≈26KB);
//   ② 不补读任何 SD store(那是 ensureSdReadyForReopen 的副作用, UI-only 页面不需要);
//   ③ 不改 SETTINGS / 不写 NVS(静默重启路径不该写 NVS)。
// 【入参】renderer —— 全局渲染器(注册 fallback 用); uiPointSize —— 要装的物理尺寸(默认 14)。
// 【返回值】true = 已装上并注册好 UI fallback; false = 软失败(调用方回落 flash 烘焙 CJK)。
bool SdCardFontSystem::beginUiOnly(GfxRenderer& renderer, uint8_t uiPointSize) {
  if (!Storage.ready()) {
    LOG_DBG("SDFS", "UI-only load skipped: SD not mounted");
    return false;
  }

  // 扫描一次(只在还没扫过时)。injectFamilyFromPath 与 begin() 同口径: 让"原地激活"的
  // .font/.cpfont 也能被找到(文件留在 SD 任意目录, 不在受管 /fonts 下)。
  if (!fontsDiscovered_) {
    registry_.discover();
    registry_.injectFamilyFromPath(SETTINGS.sdFontFamilyName, SETTINGS.sdFontFamilyPath);
    fontsDiscovered_ = true;
  }

  // 定家族: 用户已选 → 按名找; 没选 → 自动挑 CJK 家族(与 begin() 同款打分, 但【不落盘】)。
  const SdCardFontFamilyInfo* family = nullptr;
  if (SETTINGS.sdFontFamilyName[0] != '\0') {
    family = registry_.findFamily(SETTINGS.sdFontFamilyName);
    if (!family) {
      // 【不】像 begin() 那样 clearSdFontFamily(): begin() 那处清设置在开机路径是安全的
      // (family 真的不在卡上了), 但 UI-only 是静默重启路径, 此时 discover 可能刚好还没
      // 扫到该家族 → 清设置会永久丢掉用户的字体选择。只放弃本次加载。
      LOG_DBG("SDFS", "UI-only load: family '%s' not found on card (keeping setting)",
              SETTINGS.sdFontFamilyName);
      return false;
    }
  } else {
    int bestScore = 0;
    for (const auto& f : registry_.getFamilies()) {
      const int score = cjkFamilyPreferenceScore(f, SETTINGS.language);
      if (score > bestScore) {
        bestScore = score;
        family = &f;
      }
    }
    if (!family) {
      LOG_DBG("SDFS", "UI-only load: no CJK family found on card");
      return false;
    }
  }

  // 只装这一个尺寸的实例(≈8KB), 不装 reader 尺寸、不装 16pt。
  return loadUiOnlyInstance(renderer, *family, uiPointSize);
}

// [2026-11-26 阅读字号按需装卸] 装单个 UI 尺寸实例 + 登记"钳后字号 == 该尺寸"的 UI 档位
//   fallback。home/开机(begin)与传书页(beginUiOnly)共用同一实现, 口径一致。
bool SdCardFontSystem::loadUiOnlyInstance(GfxRenderer& renderer, const SdCardFontFamilyInfo& family,
                                           const uint8_t pointSize) {
  if (!manager_.loadFamilyUiOnly(family, renderer, pointSize)) {
    return false;
  }

  const int sdFontId = manager_.getFontId(family.name);
  if (sdFontId == 0) {
    LOG_ERR("SDFS", "UI-only load: font id lookup failed for %s", family.name.c_str());
    return false;
  }

  // 注册 UI fallback: 只登记【钳后字号 == 已装尺寸】的档位。
  //   必须严格对齐 —— UI 档位的 advance 口径必须与 SD 实例同尺寸, 混排会逐字错位
  //   (见 GfxRenderer::resolveTextFontId 的两级整串择优说明)。
  for (const auto& ui : kUiFontSizes) {
    const uint8_t wantPt = ui.pointSize < kMinCjkPointSize ? kMinCjkPointSize : ui.pointSize;
    if (wantPt != pointSize) continue;  // 该档位需要别的尺寸实例 → 本次不装, 不登记
    renderer.setFallbackFont(ui.fontId, sdFontId);
  }

  LOG_DBG("SDFS", "UI-only load: family=%s size=%u fontId=%d (single instance)",
          family.name.c_str(), pointSize, sdFontId);
  return true;
}

// [2026-11-26 用户指令"阅读器里的所有界面都用文字设置里选的字体"] 原"菜单临时换装全局字体"
//   的实现(swapToGlobalForMenu / restoreReaderFontAfterMenu)已整体删除:
//   ①换装 = 卸载本书实例 + 装全局 14pt 单实例, 每次进出菜单各一轮卸载/装载(≈150ms SD 读
//     + 墓碑 churn), 且期间 UI 的 CJK 回退指向全局家族 → 同一屏里正文与菜单字形不同族;
//   ②不换装不增加常驻内存: 阅读会话本来就同时驻留"本书正文字号实例 + 同家族 14pt UI 回退
//     实例"(setupUiFallbacks), 换装只是把前者换成全局家族的同名产物, 峰值实例数不变。
//   现在整个阅读会话(正文 + 菜单 + 书签/章节/脚注弹框)保持"文字设置"里选的那本书的字体。

// [重载抑制·2026-11-24 用户拍板] 实现。详见头文件 suppressForUiOnlyPage() 的说明。
// 【入参】renderer —— 全局渲染器(卸载 SD 字体用)。
// 【前置条件】调用方必须持有 RenderLock(unloadForIdle 会 delete 字体对象)。
void SdCardFontSystem::suppressForUiOnlyPage(GfxRenderer& renderer) {
  reloadSuppressed_.store(true, std::memory_order_release);
  // 先置抑制再卸载: 卸载过程可能触发 saveAdvanceCache(落盘, 不经渲染路径), 顺序保证
  // 即使中途有 CJK 查询也不会把字体重载回来。
  unloadForIdle(renderer);
}

// [UI-only 收敛·2026-11-24] 实现。详见头文件 convergeToUiOnly() 的说明。
// 【入参】renderer —— 全局渲染器; uiPointSize —— 要保留的物理尺寸(默认 14)。
// 【返回值】true = 内存里现在是"恰好一个 UI 尺寸实例"; false = 无 SD / 加载失败。
bool SdCardFontSystem::convergeToUiOnly(GfxRenderer& renderer, uint8_t uiPointSize) {
  if (!Storage.ready()) {
    // SD 没挂 → 没有 SD 字体可用(也无需收敛)。UI 中文走 flash 烘焙 CJK。
    return false;
  }

  // 已经是"恰好一个目标尺寸实例" → 什么都不做(静默重启直达路径走这里, 零开销)。
  if (manager_.loadedCount() == 1 && manager_.currentPointSize() == uiPointSize) {
    return true;
  }

  // 已加载了多实例(reader 尺寸 + 14pt + 16pt, ≈26KB)或尺寸不对 → 全卸后只装目标尺寸。
  //   unloadForIdle 内部: 落盘 advance 缓存 → manager_.unloadAll(删字体实例 + 清 fallback 表)
  //   → reapTombstonesForce 立即物理回收墓碑里的堆块(largest 回弹, 否则本次卸载等于白做)。
  //   【注意】unloadAll 会 clearFallbackFonts() —— 连 boot 期注册的 flash 烘焙 CJK fallback
  //   一起清掉。此时 UI 固定中文文案走 resolveTextFontId 的候选①'(flash 烘焙字, 内置于
  //   GfxRenderer, 不依赖 fallback 表)→ 不会 tofu; 而随后 beginUiOnly() 会立刻把 SD 的
  //   UI fallback 重新登记回来。
  unloadForIdle(renderer);

  return beginUiOnly(renderer, uiPointSize);
}

// [2026-11-11 空闲全卸载] 实现。
// 【作用】退出阅读器时把 SD 字体的全部驻留内存一次性归还堆：字形缓存/advance 表/
//         码点区间表(~12KB 大头)/kern·lig 类表/常驻 .cpfont 文件句柄全部释放，
//         largest 回弹到进书前水平。registry 保留(fontsDiscovered_ 不动)，
//         重载由 ReaderActivity::onEnter 的 ensureLoaded()(进书)与 GfxRenderer
//         CJK miss 钩子(界面动态中文)按需完成。
// 【调用前提】必须在持有 RenderLock 的路径调用(与 releaseSdCardFontCaches(true) 同一
//         上下文，即 ActivityManager::exitActivity 持锁调 onExit 期间)——unloadAll 会
//         delete SdCardFont 对象、其析构 freeAll() 把区间表等共享数组推入墓碑环，
//         渲染任务须被挡在锁外才可强制收割(零 UAF 窗口，与 2026-11-03 Fix A 同保证)。
// 【入参】renderer —— 全局渲染器引用(注销字体/清 fallback 用)。
// 【返回值】无。
void SdCardFontSystem::unloadForIdle(GfxRenderer& renderer, const bool keepUiInstanceIfSame) {
  // 无已加载字族时整体 no-op：unloadAll 无条件 clearFallbackFonts()，会连带清掉
  // boot 期注册的 flash CJK fallback(main.cpp setFallbackFont)——用户从未配置 SD
  // 字体时那才是中文动态内容的渲染来源，清了不补 → 豆腐块。此处直接返回保住它。
  if (manager_.currentFamilyName().empty()) return;

  // [2026-11-26 用户指令"不要单独拿 14pt 判断, 要拿界面用的字号比较是否一致"]
  //   判定: 退出阅读器时, 当前【驻留实例】的字号是否就是【界面在用的字号】
  //   (kUiOnlyPointSize = 界面唯一字号档)。相等 → 这份实例界面正好用得上 → 保留,
  //   home 直接复用: 省一次卸载 + 一次 SD 读(≈150ms) + 一轮墓碑 churn(碎片风险来源)。
  //   三个条件缺一不可:
  //     ① 尺寸 == 界面唯一字号档(读字号是 12/16/18pt 时界面用不上 → 该卸);
  //        注意这里比的是【实例实际驻留的尺寸】而不是设置里的读字号 —— 界面看的是实例,
  //        实例是 14 就该按 14 判。
  //     ② 单实例(多实例说明还驻留着读字号实例, 界面用不上 → 该卸);
  //     ③ 家族 == 全局家族(本书专属字体不能留给界面用)。
  //   keepUiInstanceIfSame 由调用方给出(它才知道本次会话是否用了本书字体);
  //   调用方在清 SETTINGS.bookStyle 之前取该标志。
  if (keepUiInstanceIfSame && manager_.loadedCount() == 1 &&
      manager_.currentPointSize() == kUiOnlyPointSize &&
      SETTINGS.sdFontFamilyName[0] != '\0' &&
      manager_.currentFamilyName() == SETTINGS.sdFontFamilyName) {
    LOG_INF("SDFS", "Idle unload: keep UI instance (size %u == UI size %u) - no reload needed",
            manager_.currentPointSize(), kUiOnlyPointSize);
    return;
  }

  // 作用: SdCardFont::saveAdvanceCache() -> bool —— 把内存中的 advance 布局表按
  //   contentHash 落盘到 /.aireader/fontadv/<hash>.bin。unloadForIdle 的语义 = 完整
  //   releaseRenderCache + 全量卸载，故与 releaseRenderCache 一样先落盘再清
  //   (PDF/XTC 的 onExit 没有 releaseSdCardFontCaches 前置调用，不走这一步就丢表)。
  //   写失败(卡拔出等)由内部自愈，不阻断卸载。
  for (auto& kv : renderer.getSdCardFonts()) {
    if (kv.second) kv.second->saveAdvanceCache();
  }

  // 作用: SdCardFontManager::unloadAll(renderer) -> void —— ① renderer.clearFallbackFonts()
  //   清 UI CJK 回退表(指针即将悬空)；② renderer.clearSdCardFonts() 注销 glyphMiss 上下文
  //   (只清 map，不 delete，所有权在 manager)；③ 逐实例 removeFont(fontId) 注销 fontMap
  //   条目 + delete SdCardFont(析构 freeAll：区间表/kern/mini 全走墓碑延迟释放)；④ 复位
  //   loadedFamilyName_/loadedPointSize_/loaded_。
  manager_.unloadAll(renderer);

  // 作用: SdCardFont::reapTombstonesForce() -> static void —— 绕过 2s 宽限期立即物理
  //   free 墓碑环里的全部堆块(fullIntervals ~12KB / bmpIntervals / advance 表 / mini
  //   arena)。不收割则这些块挂在环里不归还，largest 不回弹，本次卸载等于白做。
  SdCardFont::reapTombstonesForce();
  LOG_INF("SDFS", "Idle unload: all SD fonts released (heap reclaimed)");
}

void SdCardFontSystem::ensureLoaded(GfxRenderer& renderer) {
  // [重载抑制·2026-11-24 用户拍板] 传书页期间禁止任何 SD 字体重载(见头文件说明)。
  //   传书页中文全部走 flash 烘焙简体字(候选①'), 零 SD 零占用; 超出 778 字的动态中文
  //   (中文 SSID 生僻字)显示豆腐 —— 1.3.0 亦如此, 非回归。
  if (reloadSuppressed_.load(std::memory_order_acquire)) {
    return;
  }

  // [2026-11-26 用户指令"阅读器里的所有界面都用文字设置里选的字体"] 原"菜单临时换装"闸门
  //   已删除: 阅读菜单/书签/章节等内部界面不再换到全局家族, 故不再需要"换装态禁止重载"
  //   的保护 —— 菜单页 CJK miss 钩子触发 ensureLoaded 时, 解析到的正是本书家族(与当前
  //   驻留实例同族同字号 → 命中早退, 不会重复装载)。

  // [UI-only 粘滞模式·2026-11-24] 传书页等"只画 UI 文案"的页面已把内存收敛到 14pt 单实例。
  //   若此时页面渲染到 flash 烘焙字盖不住的中文(典型 = 中文 Wi-Fi SSID), resolveTextFontId
  //   会触发惰性重载钩子 → 走到本函数 → 若走全量路径(reader+14+16 ≈26KB), 精简就白做了,
  //   而且那 26KB 正好落进随后要起的 Wi-Fi+TLS+WebServer 预算里(实测 largest 30.9→6.9KB)。
  //   故 UI-only 模式下本函数也走精简路径: 保持单实例, 不升级。
  if (uiOnlyMode_.load(std::memory_order_acquire)) {
    convergeToUiOnly(renderer);
    return;
  }

  // If the web server (or another task) installed/deleted fonts, re-discover.
  // Track whether we just re-discovered so we can force a reload below even
  // when the wanted family/size still maps to the same point size — the file
  // contents on disk may have changed (e.g. user re-uploaded a new build).
  const bool registryWasDirty = registryDirty_.exchange(false, std::memory_order_acquire);
  if (registryWasDirty) {
    LOG_DBG("SDFS", "Registry dirty — re-discovering fonts");
    registry_.discover();
    // [2026-11-23 原地激活] 重扫后必须重新注入: discover() 会重建 families_, 上一轮注入的
    //   虚拟家族(记录在 sdFontFamilyPath 的任意路径字体)已被清掉, 不补注入的话当前激活的
    //   字体家族会"凭空消失"→ findFamily 失败 → clearSdFontFamily 误清用户设置。
    registry_.injectFamilyFromPath(SETTINGS.sdFontFamilyName, SETTINGS.sdFontFamilyPath);
  }

  // [2026-11-26 本书样式] 本书字体覆盖优先于全局选择。降级链: 本书字体加载失败 →
  //   【运行时清覆盖】回落全局字体 → 仍失败才走既有"清全局自愈"。全程绝不因本书字体
  //   失败而误清 SETTINGS.sdFontFamily*(那是用户的全局选择)。
  //   字号同理走生效值: 本书覆盖激活 → 本书记录的字号(吸附也只写本书记录, 见 snapFontPointSizeTo)。
  // [2026-11-26 修复"改字号没反应"·真机取证] 本书覆盖只在【本书真的选了字体】时才算
  //   "字体覆盖": 懒建档产生的档案 family 为空(只改了字号/版式, 字体仍跟随全局),
  //   旧口径只看 active → 把空家族当覆盖 → injectFamilyFromPath("", "") 空注入 +
  //   降级链误判(本书字体"加载失败" → 清覆盖)。改为 active && family 非空。
  const bool bookOverride = SETTINGS.bookStyle.active && SETTINGS.bookStyle.family[0] != '\0';
  if (bookOverride) {
    // 原地激活语义: 任意路径字体先补注入注册表(findFamily 才能命中), injectFamilyFromPath 幂等。
    registry_.injectFamilyFromPath(SETTINGS.bookStyle.family, SETTINGS.bookStyle.path);
  }
  const char* wantedFamily = SETTINGS.effSdFontFamily();
  const uint8_t effPt = SETTINGS.effFontPointSize();
  const std::string& currentFamily = manager_.currentFamilyName();

  if (wantedFamily[0] == '\0') {
    if (!currentFamily.empty()) {
      manager_.unloadAll(renderer);
    }
    // Back on a built-in family, which exists only at BUILTIN_READER_POINT_SIZES:
    // a size inherited from an SD family has to come back into that set.
    // [2026-11-26] 用【生效值】吸附, 不用全局值: 本书会话里全局字号与本书字号可以不同,
    //   拿全局值吸附会把本书选的字号冲掉(改一次字号 → 进书又被拉回全局那档)。
    snapFontPointSizeTo(snapToNearestPointSize(BUILTIN_READER_POINT_SIZES, std::size(BUILTIN_READER_POINT_SIZES),
                                               effPt));
    return;
  }

  // Reload if family changed OR if the user-selected size maps to a
  // different file than what's currently loaded OR if the registry was
  // just rediscovered (file may have been replaced on disk).
  bool familyMatches = (currentFamily == wantedFamily);
  if (familyMatches) {
    const auto* family = registry_.findFamily(wantedFamily);
    if (!family) {
      // [2026-11-26 本书样式] 家族消失: 本书覆盖 → 降级全局(不清全局设置); 全局家族消失
      //   → 保留既有"清设置自愈"。
      //   [2026-11-26 默认配置] 降级【只清字体】, 保留 active: 本书覆盖"两态"语义里
      //   "active + family 空" = 本书跟随全局字体(版式仍用本书的值)。书没有记录时的
      //   默认配置(边距 0/缩进 0/行距 1.0…)就靠这一态保住 —— 若连 active 一起清掉,
      //   整本书的版式会退回全局, 默认配置等于白设。
      if (bookOverride) {
        LOG_ERR("SDFS", "Book font family disappeared: %s (follow global font)", wantedFamily);
        SETTINGS.bookStyle.family[0] = '\0';
        SETTINGS.bookStyle.path[0] = '\0';
        return ensureLoaded(renderer);  // 单层递归: 本次按全局字体重入
      }
      LOG_DBG("SDFS", "SD font family disappeared: %s (clearing)", wantedFamily);
      manager_.unloadAll(renderer);
      SETTINGS.clearSdFontFamily();
      return;
    }
    const auto* selected = family->findNearestSize(effPt);
    const uint8_t wantedPt = selected ? selected->pointSize : 0;
    // Snap before the early return: the wanted size can already be loaded while
    // the setting still names a size this family does not ship.
    snapFontPointSizeTo(wantedPt);
    // [2026-11-27 TXT 卡顿修复] 早退复用前必须确认驻留实例不是 UI-only 轻量实例:
    //   boot/HomeActivity 的 beginUiOnly() 会驻留"同族同字号"的 14pt 单实例(advance 缓存
    //   192 条 + 跳过 SD 恢复, 为 UI 页面省内存)。本书无记录时的默认配置(简体中文
    //   NotoSansSC@14pt)与它同族同字号 → 旧逻辑在此早退, 阅读器整场跑在 192 条轻量
    //   advance 表上: 表满后 fetchAdvancesForCodepoints 恒跳过不再补充, 排版测量
    //   getAdvance miss 落 getGlyph 每字一次 SD 读 → 每页 sync load ~2s(2026-11-27
    //   真机日志实测: 2419/2165ms, 以前 17-21ms)。轻量实例只服务 UI-only 页面;
    //   阅读路径必须走下方全量重载(768 条 advance 表 + SD 恢复 + setupUiFallbacks)。
    //   全量重载后 currentIsLight()=false, 后续 CJK miss 钩子重入仍命中早退, 无抖动。
    if (!registryWasDirty && wantedPt == manager_.currentPointSize() && !manager_.currentIsLight()) return;
    LOG_DBG("SDFS", "Reloading %s: size %u -> %u%s%s", wantedFamily, manager_.currentPointSize(), wantedPt,
            registryWasDirty ? " [registry dirty]" : "",
            manager_.currentIsLight() ? " [ui-only light -> full reload]" : "");
  }

  if (!currentFamily.empty()) {
    manager_.unloadAll(renderer);
  }

  const auto* family = registry_.findFamily(wantedFamily);
  if (family && manager_.loadFamily(*family, renderer, effPt)) {
    snapFontPointSizeTo(manager_.currentPointSize());
    setupUiFallbacks(renderer);
    LOG_DBG("SDFS", "Loaded SD font family: %s", wantedFamily);
  } else if (bookOverride) {
    // [2026-11-26 本书样式] 本书字体加载失败(SD 换卡/文件被删等) → 降级为"跟随全局字体",
    //   只清字体字段、保留 active 与本书版式(同上方"家族消失"分支的理由: 默认配置的
    //   边距/缩进/行距不能因为字体缺失而丢)。不清 SETTINGS.sdFontFamily*、不落盘。
    LOG_ERR("SDFS", "Book font load failed: %s (follow global font)", wantedFamily);
    SETTINGS.bookStyle.family[0] = '\0';
    SETTINGS.bookStyle.path[0] = '\0';
    return ensureLoaded(renderer);  // 单层递归: 本次按全局字体重入
  } else if (family) {
    LOG_ERR("SDFS", "Failed to load SD font family: %s (clearing)", wantedFamily);
    SETTINGS.clearSdFontFamily();
  } else {
    LOG_DBG("SDFS", "SD font family not found: %s (clearing)", wantedFamily);
    SETTINGS.clearSdFontFamily();
  }
}

void SdCardFontSystem::setupUiFallbacks(GfxRenderer& renderer) {
  const std::string& familyName = manager_.currentFamilyName();
  if (familyName.empty()) return;  // no SD family loaded — nothing to fall back to

  const auto* family = registry_.findFamily(familyName);
  if (!family) return;

  // [2026-10-28 两级整串择优] 本函数注册的是 resolveTextFontId 的【候选②】(SD 字体):
  //   候选① = flash 烘焙字(resolveTextFontId 内置, 宏守卫) —— UI 固定文案整串走 flash,
  //   SD 失败也不 tofu; 候选② = SD 全量字库 —— 书名/作者等动态内容(flash 只有 ~778 个
  //   UI 文案用字, 人名书名必然缺)整串走 SD, 字全。两级都是【整串】决策, 无 per-glyph
  //   混排(方案A 教训: SD 16pt 与 flash 14pt 混排 → advanceX 口径不一致逐字错位)。
  // Probe the already-loaded reader-size font before paying for the UI sizes:
  // resolveTextFontId only redirects on CJK codepoints, so a Latin-only family
  // can never act as a fallback and its UI sizes would be dead weight in RAM.
  const auto readerIt = renderer.getFontMap().find(manager_.getFontId(familyName));
  if (readerIt == renderer.getFontMap().end()) return;
  // One representative codepoint per script: Han, Hiragana, Katakana, Hangul.
  static constexpr uint32_t kCjkProbes[] = {0x4E00, 0x3042, 0x30A2, 0xAC00};
  bool hasCjk = false;
  for (const uint32_t cp : kCjkProbes) {
    if (readerIt->second.hasCodepoint(cp)) {
      hasCjk = true;
      break;
    }
  }
  if (!hasCjk) {
    LOG_DBG("SDFS", "%s has no CJK coverage - skipping UI fallback sizes", familyName.c_str());
    return;
  }

  for (const auto& ui : kUiFontSizes) {
    // 作用: 把 UI 字号向上钳到 CJK 可读下限(kMinCjkPointSize = 14)再取字形。
    //       8/10/12pt 三个小号会被一并抬到 14pt —— 汉字偏高但可读, 好过豆腐块。
    const uint8_t wantPt = ui.pointSize < kMinCjkPointSize ? kMinCjkPointSize : ui.pointSize;
    const int sdFontId = manager_.loadFamilyExtraSize(*family, renderer, wantPt);
    if (sdFontId != 0) {
      // 作用: setFallbackFont(primaryFontId, fallbackFontId) -> void, 登记"候选②"。
      //       覆盖开机 main.cpp 注册的 flash 条目 —— 但 UI 文案不受影响(候选① flash 内置,
      //       整串全覆盖时优先于本条目); 只有 flash 盖不全的串(书名/作者)才落到这里。
      renderer.setFallbackFont(ui.fontId, sdFontId);
    } else {
      LOG_DBG("SDFS", "No %u pt SD glyphs for UI fallback in %s", wantPt, familyName.c_str());
    }
  }
}

int SdCardFontSystem::resolveFontId(const char* familyName, uint8_t /*pointSize*/) const {
  // The manager holds exactly one reader-size font, already selected for
  // SETTINGS.fontPointSize, so the size argument is implicit — always return
  // that font's ID. ensureLoaded() must have run for the current settings first.
  return manager_.getFontId(familyName);
}
