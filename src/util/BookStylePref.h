#pragma once

#include <CrossPointSettings.h>
#include <HalStorage.h>
#include <Logging.h>
#include <SdCardFontRegistry.h>

#include "../activities/reader/ProgressFile.h"  // writeAtomicFile(bookstyle.bin 原子写; 位于 reader 目录)

#include <cctype>
#include <cstddef>
#include <cstring>
#include <string>

// BookStylePref — 按书整套排版偏好 sidecar([2026-11-26 本书样式] 用户需求升级:
//   不只记字体, 字体设置面板里的全部参数——字体/字号/布局(行距/对齐/页边距)/样式
//   (词间距/字间距/段落缩进/段间距/专注阅读/断字)——都随书记忆)。
//
//   落盘在本书缓存目录 <cachePath>/bookstyle.bin(与 progress.bin 同目录同机制),
//   内容 = 定长 POD 结构(版本号 + 全部字段, ~210B, 存 SD 卡不占 RAM)。
//   读不到/版本不符/长度不符 = 本书无自己的设置, 整套回落全局 —— 天然无害。
//   写入走 ProgressFile::writeAtomic(tmp+rename), 断电只损临时文件, bookstyle.bin 永不半截。
//
//   冲突说明: 缓存目录按书的完整路径哈希派生(Epub.h:47 cacheDir/epub_<hash>), 同一
//   文件夹下的每本书各有一个独立目录, bookstyle.bin 互不可见、绝不串书。
namespace BookStylePref {

constexpr uint8_t kVersion = 2;
// [2026-11-26 行距改倍数制] v1 → v2: 只有 lineSpacingPct 的语义变了(旧"额外间距百分比"
//   档位索引 → 新"行高倍数"档位索引), 其余字段含义不变 → 迁移时逐字段搬运, 不作废整份档案。
constexpr uint8_t kVersionLegacyLineSpacingPct = 1;

// [2026-11-26 用户指令"默认字体是简体中文, 就是 sdcard 上的 fonts/Noto... 的字体"]
//   默认字体家族名。用户在 SD 上的字体目录约定是 /fonts/<Family>/<Family>_<size>.cpfont,
//   简体中文家族 = NotoSansSC(见 FontUpdateActivity.h:16 / MyFontsActivity.cpp:131)。
constexpr char kDefaultFontFamily[] = "NotoSansSC";

// 【作用】家族名评分(默认字体选优): 简体中文 3 分 > 泛 CJK 2 分 > 日/繁/韩 1 分, 其余 0。
//   与 SdCardFontSystem 的 cjkFamilyPreferenceScore 同口径(大小写不敏感)。
inline int defaultFamilyScore(const std::string& name) {
  std::string low = name;
  for (auto& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  const bool hasSc = (low.find("sc") != std::string::npos) || (low.find("chinese") != std::string::npos);
  const bool hasCjk = (low.find("cjk") != std::string::npos);
  if (hasSc) return 3;
  if (hasCjk) return 2;
  if ((low.find("jp") != std::string::npos) || (low.find("japanese") != std::string::npos) ||
      (low.find("tc") != std::string::npos) || (low.find("kr") != std::string::npos) ||
      (low.find("korean") != std::string::npos)) {
    return 1;
  }
  return 0;
}

// 【作用】解析"本书无记录"时该用的默认字体家族名:
//   ①注册表里确有 NotoSansSC(用户在 SD 上的 /fonts/NotoSansSC/ 或 /.fonts/NotoSansSC/)→ 用它;
//   ②否则取注册表里评分最高的中文字体家族(卡上字体不叫 NotoSansSC 时的兜底);
//   ③一个都没有(卡没挂上/无中文字体)→ 空串 = 本书字体留空 → ensureLoaded 降级链回落全局字体,
//     而本书的版式默认值(边距/缩进/行距…)仍然保留。
inline std::string resolveDefaultFamily(const SdCardFontRegistry* registry) {
  if (registry == nullptr) return std::string();
  if (registry->findFamily(kDefaultFontFamily) != nullptr) return std::string(kDefaultFontFamily);
  const SdCardFontFamilyInfo* best = nullptr;
  int bestScore = 0;
  for (const auto& fam : registry->getFamilies()) {
    const int score = defaultFamilyScore(fam.name);
    if (score > bestScore) {
      best = &fam;
      bestScore = score;
    }
  }
  return (best != nullptr) ? best->name : std::string();
}

// 定长记录(与 SETTINGS.bookStyle 字段一一对应; 版本不符整份作废回落全局)。
//   版本迁移只做一次: v1 → v2 仅 lineSpacingPct 的语义变了(见下方 read()), 其余字段照搬。
struct Data {
  uint8_t version = kVersion;
  char family[32] = "";                  // 字体家族名(空 = 跟随全局字体)
  char path[160] = "";                   // 字体文件 SD 绝对路径(.font/.cpfont)
  uint8_t fontPointSize = 14;            // 字号
  uint8_t lineSpacingPct = 0;            // 行距档(倍数档索引: 0=1.0/1=1.1/…/6=1.75)
  uint8_t paragraphAlignment = 0;        // 对齐(PARAGRAPH_ALIGNMENT 枚举值)
  uint8_t screenMargin = 20;             // 页边距(5..40 步进 5)
  uint8_t wordSpacingPct = 50;           // 词间距(空格宽档 0/25/50/75/100, 有效=原宽×(50+pct)/100)
  uint8_t letterSpacingPx = 0;           // 字间距(px 0..4)
  uint8_t paraIndentChars = 4;           // 段落缩进(0/2/4/6/8 字)
  uint8_t extraParagraphSpacing = 1;     // 段间距三档 0 紧/1 标/2 宽
  uint8_t focusReadingEnabled = 0;       // 专注阅读
  uint8_t hyphenationEnabled = 0;        // 断字(英文断行)
};

// 【作用】读取本书整套排版设置。
// 【返回值】bool —— true=读到了完整且版本匹配的记录; false=无设置(多数书)/损坏(整份作废)。
inline bool read(const std::string& cachePath, Data& out) {
  // [2026-11-26 修复"本书设置永远不生效"·真机日志取证] 缓冲必须【多给 1 字节】:
  //   SDCardManager::readFileToBuffer 的 maxBytes==0 语义是"最多读 bufferSize-1 字节"
  //   (给结尾 '\0' 留位, 见 SDCardManager.cpp:268)。本函数原先传 bufferSize=sizeof(Data)
  //   → 永远只读到 sizeof(Data)-1 字节 → 长度校验 n != sizeof(Data) 失败 → 本书档案
  //   每次都被当成"无记录" → 改过的字体/字号下次进书全部失效(用户实测: 选了字体退出
  //   再进书不加载)。多给 1 字节后 maxToRead 恰好 == sizeof(Data), 读满即通过。
  char buf[sizeof(Data) + 1];
  const size_t n = Storage.readFileToBuffer((cachePath + "/bookstyle.bin").c_str(), buf, sizeof(buf));
  if (n != sizeof(Data)) {
    return false;  // 无设置/半截(理论上有原子写不会半截)/超长 —— 一律按"无记录"处理
  }
  memcpy(&out, buf, sizeof(Data));
  // [2026-11-26 行距改倍数制] 版本迁移: v1 的 lineSpacingPct 是"额外间距百分比"档位索引,
  //   v2 起是"行高倍数"档位索引(0=1.0 起)。只有这一个字段语义变了, 其余字段照搬,
  //   所以老档案不整份作废(否则用户已按书调好的字体/字号/版式会丢)。迁移后写回即成 v2。
  if (out.version == kVersionLegacyLineSpacingPct) {
    out.lineSpacingPct = CrossPointSettings::migrateLineSpacingLevel(out.lineSpacingPct);
    out.version = kVersion;
    LOG_DBG("BSTY", "Book style v1 -> v2 (line spacing %u migrated)", out.lineSpacingPct);
  } else if (out.version != kVersion) {
    LOG_DBG("BSTY", "Book style version mismatch: %u != %u, ignoring", out.version, kVersion);
    return false;
  }
  out.family[sizeof(out.family) - 1] = '\0';
  out.path[sizeof(out.path) - 1] = '\0';
  return true;
}

// 【作用】写入本书整套排版设置(原子: tmp+rename)。
inline bool write(const std::string& cachePath, const Data& d) {
  Data copy = d;
  copy.version = kVersion;
  const bool ok =
      ProgressFile::writeAtomicFile(cachePath, "bookstyle.bin", reinterpret_cast<const uint8_t*>(&copy),
                                    sizeof(copy));
  if (!ok) {
    LOG_ERR("BSTY", "Failed to write book style: %s", (cachePath + "/bookstyle.bin").c_str());
  }
  return ok;
}

// 【作用】清除本书排版设置(回到"跟随全局")。文件不存在时静默成功。
inline void clear(const std::string& cachePath) {
  Storage.remove((cachePath + "/bookstyle.bin").c_str());
}

// ----SETTINGS.bookStyle ↔ Data 双向字段拷贝(集中一处, 字段增减只改这里)----

// 【作用】从本书覆盖组装落盘记录(active 位不落盘, 字体字段原样带出)。
inline Data dataFromOverride(const CrossPointSettings::BookStyleOverride& o) {
  Data d;
  snprintf(d.family, sizeof(d.family), "%s", o.family);
  snprintf(d.path, sizeof(d.path), "%s", o.path);
  d.fontPointSize = o.fontPointSize;
  d.lineSpacingPct = o.lineSpacingPct;
  d.paragraphAlignment = o.paragraphAlignment;
  d.screenMargin = o.screenMargin;
  d.wordSpacingPct = o.wordSpacingPct;
  d.letterSpacingPx = o.letterSpacingPx;
  d.paraIndentChars = o.paraIndentChars;
  d.extraParagraphSpacing = o.extraParagraphSpacing;
  d.focusReadingEnabled = o.focusReadingEnabled;
  d.hyphenationEnabled = o.hyphenationEnabled;
  return d;
}

// 【作用】把落盘记录回填进本书覆盖(不动 active, 由调用方置位)。
inline void applyToOverride(CrossPointSettings::BookStyleOverride& o, const Data& d) {
  snprintf(o.family, sizeof(o.family), "%s", d.family);
  snprintf(o.path, sizeof(o.path), "%s", d.path);
  o.fontPointSize = d.fontPointSize;
  o.lineSpacingPct = d.lineSpacingPct;
  o.paragraphAlignment = d.paragraphAlignment;
  o.screenMargin = d.screenMargin;
  o.wordSpacingPct = d.wordSpacingPct;
  o.letterSpacingPx = d.letterSpacingPx;
  o.paraIndentChars = d.paraIndentChars;
  o.extraParagraphSpacing = d.extraParagraphSpacing;
  o.focusReadingEnabled = d.focusReadingEnabled;
  o.hyphenationEnabled = d.hyphenationEnabled;
}

// 【作用】"本书首次建档"时的排版字段种子 = 当前全局值(字体字段由调用方按所选字体填)。
inline Data dataFromGlobals(const CrossPointSettings& s) {
  Data d;
  d.fontPointSize = s.fontPointSize;
  d.lineSpacingPct = s.lineSpacingPct;
  d.paragraphAlignment = s.paragraphAlignment;
  d.screenMargin = s.screenMargin;
  d.wordSpacingPct = s.wordSpacingPct;
  d.letterSpacingPx = s.letterSpacingPx;
  d.paraIndentChars = s.paraIndentChars;
  d.extraParagraphSpacing = s.extraParagraphSpacing;
  d.focusReadingEnabled = s.focusReadingEnabled;
  d.hyphenationEnabled = s.hyphenationEnabled;
  return d;
}

// 【作用】"本书无记录"时的【固定默认配置】(2026-11-26 用户指令):
//   "当前图书在阅读器里面的字体模式没有记录的时候, 你要有默认的配置, 默认字体是简体中文
//    (就是 sdcard 上的 fonts/Noto... 的字体), 字号 14pt, 行距 1.0, 字间距 0,
//    额外段落间距 标准, 段落缩进 0, 对齐 截断, 屏幕边距 0。样式里面的默认都是关。"
//
//   【与 dataFromGlobals 的区别 —— 这是本函数存在的全部意义】
//   dataFromGlobals = 照抄当前全局值(书跟着全局走); 本函数 = 一套【与全局无关】的固定
//   默认值(同一本书在任何机器、任何全局设置下, 无记录时看到的排版都一致)。用户改全局
//   设置不会影响没配过的书。
//
//   字段口径:
//     字体   = 简体中文家族(NotoSansSC, 路径留空 → 由注册表按家族名解析, 兼容 /fonts 与
//              /.fonts 两种位置); 解析不到 → 留空 = 跟随全局字体(见 resolveDefaultFamily)。
//     字号   = 14pt(= CrossPointSettings::DEFAULT_FONT_POINT_SIZE, 也是 CJK 可读下限)。
//     行距   = 档位 0 = 1.0 倍(见 CrossPointSettings::lineCompressionForLevel)。
//     字间距 = 0px; 段落缩进 = 0 字; 额外段落间距 = 1(标准)。
//     对齐   = JUSTIFIED(枚举值 0 = 设置页文案「截断+对齐」)。
//     边距   = 0(注意: 全局默认是 5, 这里按用户指令取 0)。
//     样式   = 专注阅读 / 断字 全关。
//     词间距 = 50 中性(该选项已从文字设置面板移除, 恒不生效 —— 见 CrossPointSettings)。
inline Data dataFromDefaults(const SdCardFontRegistry* registry = nullptr) {
  Data d;
  const std::string fam = resolveDefaultFamily(registry);
  snprintf(d.family, sizeof(d.family), "%s", fam.c_str());
  d.path[0] = '\0';  // 路径留空: 由注册表按家族名解析(受管目录里的家族无需注入)
  d.fontPointSize = 14;
  d.lineSpacingPct = 0;  // 1.0 倍
  d.paragraphAlignment = CrossPointSettings::JUSTIFIED;
  d.screenMargin = 0;
  d.wordSpacingPct = 50;  // 中性(词间距已移除)
  d.letterSpacingPx = 0;
  d.paraIndentChars = 0;
  d.extraParagraphSpacing = 1;  // 标准
  d.focusReadingEnabled = 0;    // 样式: 专注阅读 关
  d.hyphenationEnabled = 0;     // 样式: 断字 关
  return d;
}

}  // namespace BookStylePref
