#include "CrossPointSettings.h"

#include <I18n.h>
#include <Logging.h>
#include <ObfuscationUtils.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <string>

#include "I18nKeys.h"
#include "ReaderFontSizes.h"
#include "SettingsList.h"
#include "fontIds.h"

namespace {

// Stack buffer for "<key>_obf" key construction — avoids a std::string
// allocation per obfuscated setting on every save and load.
constexpr size_t OBF_KEY_BUF = 64;

// Null-terminated copy into a fixed-size settings field.
void copyToField(char* dest, const char* src, const size_t maxLen) {
  strncpy(dest, src, maxLen - 1);
  dest[maxLen - 1] = '\0';
}

}  // namespace

void CrossPointSettings::validateFrontButtonMapping(CrossPointSettings& settings) {
  const uint8_t mapping[] = {settings.frontButtonBack, settings.frontButtonConfirm, settings.frontButtonLeft,
                             settings.frontButtonRight};
  for (size_t i = 0; i < 4; i++) {
    for (size_t j = i + 1; j < 4; j++) {
      if (mapping[i] == mapping[j]) {
        settings.frontButtonBack = FRONT_HW_BACK;
        settings.frontButtonConfirm = FRONT_HW_CONFIRM;
        settings.frontButtonLeft = FRONT_HW_LEFT;
        settings.frontButtonRight = FRONT_HW_RIGHT;
        return;
      }
    }
  }
}

uint8_t CrossPointSettings::sleepTimeoutEnumToMinutes(const uint8_t legacyValue) {
  switch (legacyValue) {
    case SLEEP_1_MIN:
      return 1;
    case SLEEP_5_MIN:
      return 5;
    case SLEEP_15_MIN:
      return 15;
    case SLEEP_30_MIN:
      return 30;
    case SLEEP_10_MIN:
    default:
      return 10;
  }
}

void CrossPointSettings::toJson(JsonDocument& doc) const {
  const CrossPointSettings& s = *this;

  for (const auto& info : getSettingsList()) {
    if (!info.key) continue;
    // Dynamic entries (KOReader etc.) are stored in their own files — skip.
    if (!info.valuePtr && !info.stringOffset) continue;

    if (info.stringOffset) {
      const char* strPtr = (const char*)&s + info.stringOffset;
      if (info.obfuscated) {
        char obfKey[OBF_KEY_BUF];
        snprintf(obfKey, sizeof(obfKey), "%s_obf", info.key);
        doc[obfKey] = obfuscation::obfuscateToBase64(strPtr);
      } else {
        doc[info.key] = strPtr;
      }
    } else {
      doc[info.key] = s.*(info.valuePtr);
    }
  }

  // Front button remap — managed by RemapFrontButtons sub-activity, not in SettingsList.
  doc["frontButtonBack"] = frontButtonBack;
  doc["frontButtonConfirm"] = frontButtonConfirm;
  doc["frontButtonLeft"] = frontButtonLeft;
  doc["frontButtonRight"] = frontButtonRight;
  // Font family and size — both use dynamic getter/setters in SettingsList (the
  // option lists depend on the SD font registry), so the generic loop skips them.
  doc["fontFamily"] = fontFamily;
  doc["fontSize"] = fontPointSize;
  // [2026-11-25 v5·版式补齐] 词间距/字间距/段落缩进 —— 不进 SettingsList(仅阅读菜单文字设置
  //   面板编辑), 手动持久化, 与 fontFamily/fontSize 同套路。行距 7 档(lineSpacingPct, 存档键
  //   lineSpacingMul)由 SettingsList Enum 条目走通用循环, 不在此重复。
  doc["wordSpacingPct"] = wordSpacingPct;
  doc["letterSpacingPx"] = letterSpacingPx;
  doc["paraIndentChars"] = paraIndentChars;
  // 【TXT 阅读菜单】自动翻页间隔 —— 刻意不进 SettingsList(不出现在板端设置列表),
  //   故这里手动保存, 与下面 fontFamily / frontButtonBack 同一套路。
  // [2026-11-23 用户指令"深色做成记忆开关"] 阅读深色开关恢复持久化(0=关默认, 1=开),
  //   作用域仍限阅读会话(两个阅读器 onEnter 应用/onExit 恢复, 见 CrossPointSettings.h 注释)。
  doc["readerAutoTurnOption"] = readerAutoTurnOption;
  doc["readerDarkMode"] = readerDarkMode;
  // 屏幕全局方向(竖屏/反转/横屏): 经设置页 Read Ori 切换, 必须落盘 NVS; 否则任何软重启(silentRestart)
  //   后均回退默认 PORTRAIT —— 见 2026-10-14 Issue #2 修复(此前漏序列化, 翻转设置重启即丢)。
  doc["orientation"] = orientation;
  // 晃动翻页开关(e39p1 MXC6655XA)—— 与 readerDarkMode 同套路, 不进 SettingsList, 手动保存。
  doc["shakePageTurn"] = shakePageTurn;
  // SD card font family name — not in SettingsList, save manually
  if (sdFontFamilyName[0] != '\0') {
    doc["sdFontFamilyName"] = sdFontFamilyName;
  }
  // [2026-11-23 路径直达] 原地激活字体路径 — save manually
  if (sdFontFamilyPath[0] != '\0') {
    doc["sdFontFamilyPath"] = sdFontFamilyPath;
  }
  // [2026-11-23 我的字体登记表] 激活历史数组 — save manually(空表不写键, 旧存档兼容)
  if (sdFontHistoryCount > 0) {
    JsonArray histArr = doc["sdFontHistory"].to<JsonArray>();
    for (size_t i = 0; i < sdFontHistoryCount; ++i) {
      JsonObject e = histArr.add<JsonObject>();
      e["n"] = sdFontHistory[i].name;  // 键名压缩: n=名字 p=路径(8 条全量 ~2.5KB JSON, 省一点是一点)
      e["p"] = sdFontHistory[i].path;
    }
  }
  // Dictionary folder name — uses dynamic getter/setter in SettingsList, save manually
  if (dictionaryName[0] != '\0') {
    doc["dictionaryName"] = dictionaryName;
  }
  // Selected sleep wallpaper source path — not in SettingsList, save manually
  if (sleepImagePath[0] != '\0') {
    doc["sleepImagePath"] = sleepImagePath;
  }

  // Language -- managed by LanguageSelectActivity, not in SettingsList.
  // Stored as ISO code string ("EN", "DE", ...) for stability across enum reorders.
  doc["language"] = (language < getLanguageCount()) ? LANGUAGE_CODES[language] : "EN";
}

bool CrossPointSettings::fromJson(JsonVariantConst doc) {
  CrossPointSettings& s = *this;
  bool needsResave = false;

  auto clamp = [](uint8_t val, uint8_t maxVal, uint8_t def) -> uint8_t { return val < maxVal ? val : def; };

  for (const auto& info : getSettingsList()) {
    if (!info.key) continue;
    // Dynamic entries (KOReader etc.) are stored in their own files — skip.
    if (!info.valuePtr && !info.stringOffset) continue;

    if (info.stringOffset) {
      // destPtr starts out holding the struct-initializer default; it stays that
      // way unless the document actually carries a value for this key.
      char* destPtr = (char*)&s + info.stringOffset;
      if (info.stringMaxLen == 0) {
        LOG_ERR("CPS", "Misconfigured SettingInfo: stringMaxLen is 0 for key '%s'", info.key);
        destPtr[0] = '\0';
        needsResave = true;
        continue;
      }

      bool loaded = false;
      if (info.obfuscated) {
        char obfKey[OBF_KEY_BUF];
        snprintf(obfKey, sizeof(obfKey), "%s_obf", info.key);
        bool ok = false;
        const std::string decoded = obfuscation::deobfuscateFromBase64(doc[obfKey] | "", &ok);
        if (ok && !decoded.empty()) {
          copyToField(destPtr, decoded.c_str(), info.stringMaxLen);
          loaded = true;
        }
      }
      if (!loaded) {
        // Read as const char*, never `| std::string(...)`: ArduinoJson's
        // std::string converter drags a per-TU copy of the serializer into
        // flash. See the note in PersistableStore.h.
        const char* raw = doc[info.key].is<const char*>() ? doc[info.key].as<const char*>() : nullptr;
        if (raw) {
          // Obfuscated field recovered from a legacy plaintext value -> resave.
          if (info.obfuscated && strcmp(raw, destPtr) != 0) needsResave = true;
          copyToField(destPtr, raw, info.stringMaxLen);
        }
      }
    } else {
      const uint8_t fieldDefault = s.*(info.valuePtr);  // struct-initializer default, read before we overwrite it
      // [2026-08-21] 该键是否真在存档 JSON 中: 用于区分"来自 NVS 持久化"与"用代码默认值"。
      // 键缺失 -> isNull()==true -> present==false; 键值合法(含 0) -> present==true。
      const bool present = !doc[info.key].isNull();
      uint8_t v = doc[info.key] | fieldDefault;
      if (info.type == SettingType::ENUM) {
        v = clamp(v, (uint8_t)info.enumValues.size(), fieldDefault);
      } else if (info.type == SettingType::TOGGLE) {
        v = clamp(v, (uint8_t)2, fieldDefault);
      } else if (info.type == SettingType::VALUE) {
        if (v < info.valueRange.min)
          v = info.valueRange.min;
        else if (v > info.valueRange.max)
          v = info.valueRange.max;
      }
      s.*(info.valuePtr) = v;
      // [2026-08-21] 记录 power-off timer 的值来源: 存档中有该键=来自 NVS 持久化, 否则=代码默认值。
      if (info.key && strcmp(info.key, "powerOffTimeoutMinutes") == 0) {
        s.powerOffTimeoutFromNvs = present;
      }
    }
  }

  if (doc["sleepTimeoutMinutes"].isNull() && !doc["sleepTimeout"].isNull()) {
    const uint8_t legacyValue =
        clamp(doc["sleepTimeout"] | (uint8_t)SLEEP_10_MIN, SLEEP_TIMEOUT_COUNT, (uint8_t)SLEEP_10_MIN);
    sleepTimeoutMinutes = sleepTimeoutEnumToMinutes(legacyValue);
    needsResave = true;
  }
  // Front button remap — managed by RemapFrontButtons sub-activity, not in SettingsList.
  frontButtonBack = clamp(doc["frontButtonBack"] | (uint8_t)FRONT_HW_BACK, FRONT_BUTTON_HARDWARE_COUNT, FRONT_HW_BACK);
  frontButtonConfirm =
      clamp(doc["frontButtonConfirm"] | (uint8_t)FRONT_HW_CONFIRM, FRONT_BUTTON_HARDWARE_COUNT, FRONT_HW_CONFIRM);
  frontButtonLeft = clamp(doc["frontButtonLeft"] | (uint8_t)FRONT_HW_LEFT, FRONT_BUTTON_HARDWARE_COUNT, FRONT_HW_LEFT);
  frontButtonRight =
      clamp(doc["frontButtonRight"] | (uint8_t)FRONT_HW_RIGHT, FRONT_BUTTON_HARDWARE_COUNT, FRONT_HW_RIGHT);
  validateFrontButtonMapping(s);

  // [2026-11-25 用户指令·阅读菜单"文字设置"] 字号解除钉死: 阅读菜单新增文字设置面板,
  //   字号可在当前字体家族实际支持的字号列表里调整(面板列表来自 readerFontPointSizes()。
  //   漂移防护改由两层吸附兜住, 不再开机强制回 14: ① 本处显式读回 doc["fontSize"](fontSize
  //   是 SettingsList 动态条目, 通用循环跳过, 必须手动读 —— 与上方 fontFamily 同款口径),
  //   缺失键回 DEFAULT 并 clamp 到内置字号域 [12,18]; ② getReaderFontId() 渲染时
  //   snapToNearestPointSize 吸附到当前家族实际存在的字号(不落盘, 恒定映射 → 不漂移)。
  //   新用户默认仍为 DEFAULT_FONT_POINT_SIZE(14)。
  fontPointSize = std::clamp(doc["fontSize"] | (uint8_t)DEFAULT_FONT_POINT_SIZE, (uint8_t)12, (uint8_t)18);
  // [2026-11-26 用户指令"行距改成倍数, 1.0 是默认"] 行距档位语义变更 + 存档换键:
  //   旧"额外间距百分比"档(索引 0..6, 系数 (100+pct)/120)→ 新"行高倍数"档(索引 0..6,
  //   1.0 起)。存档键同步换名: 旧键 lineSpacingPct → 新键 lineSpacingMul(SettingsList 条目
  //   已改绑新键, 通用循环只读新键; 旧键缺失时通用循环落回代码默认 = 新默认档 0 = 1.0)。
  //   迁移链: 远古键 lineSpacing(3 档: 紧/常/宽) → 旧键 lineSpacingPct(7 档百分比)
  //   → 新键 lineSpacingMul(7 档倍数)。仅当新键缺失时迁移一次, 迁移后立即重存(新键落盘)。
  //   未改过行距的用户: 旧默认(百分比档 2 → 系数 1.0)→ 新档 0(倍数 1.0), 行距零变化。
  if (!doc["lineSpacingMul"].is<uint8_t>()) {
    if (doc["lineSpacingPct"].is<uint8_t>()) {
      lineSpacingPct = migrateLineSpacingLevel(doc["lineSpacingPct"].as<uint8_t>());
      needsResave = true;
    } else if (doc["lineSpacing"].is<uint8_t>()) {
      // 远古 3 档直映射到新倍数档: 紧(0.95)→1.0(新表无更紧档) / 常(1.0)→1.0 / 宽(1.1)→1.1。
      switch (doc["lineSpacing"].as<uint8_t>()) {
        case 2:
          lineSpacingPct = 1;
          break;
        case 0:
        case 1:
        default:
          lineSpacingPct = LINE_SPACING_DEFAULT;
          break;
      }
      needsResave = true;
    }
  }
  // [2026-11-25 v5·版式补齐] 词间距/字间距/段落缩进: 与 toJson 对称手动读取, 缺失键回默认
  //   (词间距 50=正常空格宽, 字间距 0, 缩进 4 字)。词间距 0..100 / 字间距 0..4 / 缩进 0..8 越界钳制。
  // [2026-11-26 用户指令"词间距移除掉, 不要生效"] 恒归一化为中性 50(旧值一律丢弃)。
  wordSpacingPct = 50;
  letterSpacingPx = clamp(doc["letterSpacingPx"] | (uint8_t)0, (uint8_t)5, (uint8_t)0);
  paraIndentChars = clamp(doc["paraIndentChars"] | (uint8_t)4, (uint8_t)9, (uint8_t)4);
  // [2026-11-23 用户指令"深色做成记忆开关"] 阅读深色开关恢复持久化(0=关默认/1=开),
  //   读取段见下方 readerDarkMode 行; 作用域限阅读会话(见 CrossPointSettings.h 成员注释)。
  // 晃动翻页: 合法值 0/1, 缺失或越界回退默认 1(开)。升级旧存档无此键时默认开启。
  shakePageTurn = clamp(doc["shakePageTurn"] | (uint8_t)1, 2, 1);
  // 自动翻页间隔(秒): 0=关, 2..60=每隔 N 秒翻页。与 toJson 对称手动读取。
  //   旧存档语义为档位索引 0-4(1=1,2=3,3=6,4=12 页/分), 升级映射:
  //   先 clamp 到 [0,60]; 若值为 1(旧档位 1 或误输入 1) 钳到最小有效间隔 2 秒;
  //   旧档位 2/3/4 直接作为 2/3/4 秒沿用(原 key 名不变, 仅语义由索引转秒数)。
  {
    uint8_t v = clamp(doc["readerAutoTurnOption"] | (uint8_t)0, (uint8_t)60, (uint8_t)0);
    if (v == 1) v = 2;  // 1 秒无实际意义且旧档位 1 也映射为 2 秒(最小有效间隔)
    if (v > 60) v = 60;
    readerAutoTurnOption = v;
  }
  // [2026-11-23 用户指令"深色做成记忆开关"] 阅读深色开关: 合法值 0/1, 缺失或越界回退默认 0(关)。
  //   clamp(val, maxVal, def) = val<maxVal ? val : def → 0/1 原样通过, ≥2 与缺失键回 0。
  readerDarkMode = clamp(doc["readerDarkMode"] | (uint8_t)0, (uint8_t)2, (uint8_t)0);
  // 屏幕全局方向: 与 toJson 对称手动读取; 合法值 0..ORIENTATION_COUNT-1, 缺失/越界回退默认 PORTRAIT。
  orientation = clamp(doc["orientation"] | (uint8_t)PORTRAIT, (uint8_t)ORIENTATION_COUNT, (uint8_t)PORTRAIT);

  // Font family — uses dynamic getter/setter in SettingsList so the generic loop skips it.
  const uint8_t storedFontFamily = doc["fontFamily"] | (uint8_t)0;
  fontFamily = clamp(storedFontFamily, BUILTIN_FONT_COUNT, 0);
  // SD card font family name — not in SettingsList, load manually
  const char* sfn = doc["sdFontFamilyName"] | "";
  strncpy(sdFontFamilyName, sfn, sizeof(sdFontFamilyName) - 1);
  sdFontFamilyName[sizeof(sdFontFamilyName) - 1] = '\0';
  // [2026-11-23 路径直达] 原地激活字体路径, 与家族名成对读写
  copyToField(sdFontFamilyPath, doc["sdFontFamilyPath"] | "", sizeof(sdFontFamilyPath));
  // [2026-11-23 我的字体登记表] 激活历史数组, 与 toJson 对称手动读取;
  //   逐条校验名字非空, 超上限/坏条目直接丢弃(坏档自愈, 不 needsResave —— 下次登记时自然重写)。
  //   缺键/类型不符时 as<JsonArrayConst>() 得 null 数组, 迭代零次 = 空表(RecentBooksStore 同款口径)。
  sdFontHistoryCount = 0;
  JsonArrayConst histArr = doc["sdFontHistory"].as<JsonArrayConst>();
  for (JsonObjectConst e : histArr) {
    if (sdFontHistoryCount >= SD_FONT_HISTORY_MAX) break;
    const char* hn = e["n"] | "";
    if (hn[0] == '\0') continue;  // 无名字的坏条目跳过
    SdFontHistoryEntry& dst = sdFontHistory[sdFontHistoryCount];
    strncpy(dst.name, hn, sizeof(dst.name) - 1);
    dst.name[sizeof(dst.name) - 1] = '\0';
    copyToField(dst.path, e["p"] | "", sizeof(dst.path));
    ++sdFontHistoryCount;
  }
  if (storedFontFamily == LEGACY_OPENDYSLEXIC && sdFontFamilyName[0] == '\0') {
    fontFamily = NOTOSERIF;
    strncpy(sdFontFamilyName, "OpenDyslexic", sizeof(sdFontFamilyName) - 1);
    sdFontFamilyName[sizeof(sdFontFamilyName) - 1] = '\0';
    needsResave = true;
  } else if (storedFontFamily >= BUILTIN_FONT_COUNT) {
    needsResave = true;
  }
  // Dictionary folder name — uses dynamic getter/setter in SettingsList, load manually
  copyToField(dictionaryName, doc["dictionaryName"] | "", sizeof(dictionaryName));
  // Selected sleep wallpaper source path — not in SettingsList, load manually
  copyToField(sleepImagePath, doc["sleepImagePath"] | "", sizeof(sleepImagePath));

  // Language -- stored as code string for stability across enum reorders.
  if (doc["language"].is<const char*>()) {
    language = static_cast<uint8_t>(I18n::languageFromCode(doc["language"].as<const char*>()));
  }

  if (needsResave) {
    LOG_DBG("CPS", "Resaving settings to update format");
    requestResave();
  }

  LOG_DBG("CPS", "Settings loaded from file");

  return true;
}

CrossPointSettings::StatusBarSpec CrossPointSettings::statusBarSpec() const {
  StatusBarSpec spec;
  spec.showChapterPageCount = statusBarChapterPageCount != 0;
  spec.showBookProgressPercent = statusBarBookProgressPercentage != 0;
  spec.titleMode = statusBarTitle;
  spec.showBattery = statusBarBattery != 0;
  spec.showBatteryPercent = hideBatteryPercentage == HIDE_NEVER;
  spec.clockMode = statusBarClock;
  spec.clock12h = clockFormat == 1;
  spec.clockUtcOffsetQ = clockUtcOffsetQ;
  spec.progressBarMode = statusBarProgressBar;
  spec.progressBarHeightPx =
      statusBarProgressBar != HIDE_PROGRESS ? static_cast<uint8_t>((statusBarProgressBarThickness + 1) * 2) : 0;
  spec.xtcMode = xtcStatusBarMode;
  return spec;
}

ReaderRenderSpec CrossPointSettings::readerRenderSpec(const uint16_t viewportWidth,
                                                      const uint16_t viewportHeight) const {
  ReaderRenderSpec spec;
  // [2026-11-26 本书样式] 排版参数一律取生效值(eff*): 本书覆盖激活 → 本书记录, 否则 → 全局。
  //   spec 进 SCT 缓存校验, 本书参数变化自动失效重建, 无需额外失效逻辑。
  spec.fontId = getReaderFontId();
  spec.lineCompression = getReaderLineCompression();
  // [2026-11-26 v7.2 段间距三档复活] 恢复写入(2026-10-29 曾注释): 0=紧凑/1=标准(+半行)/2=宽松(+全行)。
  spec.extraParagraphSpacing = effExtraParagraphSpacing();
  spec.paragraphAlignment = effParagraphAlignment();
  spec.viewportWidth = viewportWidth;
  spec.viewportHeight = viewportHeight;
  // [2026-11-26 v7.6 断字复活] 恢复写入(2026-10-29 曾随一批不稳定开关注释隐藏): 英文断行进 spec,
  //   引擎(FLASH 常量 Liang trie + 定长栈缓冲, 零堆分配)与 SCT 头校验字段(Section.cpp:200 spec
  //   比对不符自动全书重建)原本就绪, 面板"样式→断字"行已存在, 此行即通电。中文书含 CJK 的词走
  //   containsCjkBreakableCodepoint 分支整词入队, 不经断字, 零影响。
  spec.hyphenationEnabled = effHyphenation();
  // [2026-11-07] 原 spec.embeddedStyle = embeddedStyle != 0; 已随 EPUB 书籍 CSS 样式布局整体移除
  //   (ReaderRenderSpec 不再有 embeddedStyle 字段)。
  spec.imageRendering = imageRendering;
  spec.focusReadingEnabled = effFocusReading();
  // [2026-11-26 v6·EPUB 版式接入] 词间距/字间距/段落缩进进 spec(此前仅 TXT 引擎消费, EPUB 未接;
  //   现经 spec → ChapterHtmlSlimParser → ParsedText 全链生效, 且进 SCT 头校验触发重建)。
  //   [2026-11-26 用户指令"词间距移除掉, 不要生效"] 词间距恒中性 100(引擎 applyWordSpacing
  //   见 100 直接返回原宽)—— 不再随设置变化。
  spec.wordSpacingScalePct = 100;
  spec.letterSpacingPx = effLetterSpacingPx();
  spec.paraIndentChars = effParaIndentChars();
  return spec;
}

// [2026-11-26 用户指令"行距改成倍数, 1.0 是默认"] 档位 → 行高倍数表(1.0 起, 逐档递增)。
//   倍数 = 行高 ÷ 字体自然行高(advanceY)。旧表是"额外间距百分比"再经 (100+pct)/120 换算,
//   换算后旧默认档(+20%)恰为 1.0 —— 新表直接把 1.0 放在首位当默认档, 未改过行距的用户
//   升级后行距完全不变(系数都是 1.0), 改过行距的用户按 migrateLineSpacingLevel 就近映射。
float CrossPointSettings::lineCompressionForLevel(const uint8_t level) {
  static constexpr float kMulTable[LINE_SPACING_LEVELS] = {1.00f, 1.10f, 1.20f, 1.30f,
                                                            1.45f, 1.60f, 1.75f};
  const uint8_t idx = (level < LINE_SPACING_LEVELS) ? level : LINE_SPACING_DEFAULT;
  return kMulTable[idx];
}

// [2026-11-26 行距改倍数制·升级迁移] 旧"额外间距百分比"档位索引 → 新"倍数"档位索引。
//   旧系数(100+pct)/120 = {0.833, 0.917, 1.000, 1.083, 1.208, 1.333, 1.458};
//   新倍数               = {1.00,  1.10,  1.20,  1.30,  1.45,  1.60,  1.75};
//   就近映射: 旧 0/1/2 → 新 0(新表没有比 1.0 更紧的档), 旧 3→1, 4→2, 5→3, 6→4。
//   越界(旧默认哨兵 20 等)→ 新默认档 0(1.0)。
uint8_t CrossPointSettings::migrateLineSpacingLevel(const uint8_t oldLevel) {
  static constexpr uint8_t kMap[] = {0, 0, 0, 1, 2, 3, 4};
  return (oldLevel < LINE_SPACING_LEVELS) ? kMap[oldLevel] : LINE_SPACING_DEFAULT;
}

float CrossPointSettings::getReaderLineCompression() const {
  // [2026-11-25 v5·行距 7 档] 不再按字体家族分岔: SD 字体与内置字体统一用档位公式
  //   (默认档 +20% → 1.0; 内置字体旧默认 NotoSans 0.95 的差异由档位自由度弥补)。
  //   [2026-11-26 本书样式] 档位走生效值(本书覆盖激活 → 本书记录的行距档)。
  return lineCompressionForLevel(effLineSpacingPct());
}

unsigned long CrossPointSettings::getSleepTimeoutMs() const {
  if (sleepTimeoutMinutes >= SLEEP_TIMEOUT_NEVER_MINUTES) return 0UL;
  const uint8_t minutes =
      std::clamp(sleepTimeoutMinutes, MIN_SLEEP_TIMEOUT_MINUTES, static_cast<uint8_t>(SLEEP_TIMEOUT_NEVER_MINUTES - 1));
  return static_cast<unsigned long>(minutes) * 60UL * 1000UL;
}

int CrossPointSettings::getRefreshFrequency() const {
  switch (refreshFrequency) {
    case REFRESH_1:
      return 1;
    case REFRESH_5:
      return 5;
    case REFRESH_10:
      return 10;
    case REFRESH_15:
    default:
      return 15;
    case REFRESH_30:
      return 30;
  }
}

void CrossPointSettings::clearSdFontFamily() {
  sdFontFamilyName[0] = '\0';
  // [2026-11-23 路径直达] 路径与家族名必须成对清除——只清名字不清路径的话,
  //   下次开机会按残留路径重新注入虚拟家族, "已删除"的字体诈尸。
  sdFontFamilyPath[0] = '\0';
  // [2026-11-12 正文字号钉死 16] 原为 snapToNearestPointSize 就近吸附——与字号固定 16
  //   的决定冲突, 改为恒 16(fromJson 每次开机也会强制纠正, 双保险)。
  fontPointSize = DEFAULT_FONT_POINT_SIZE;
  saveToFile();
}

// [2026-11-23 我的字体登记表] 实现, 语义见 CrossPointSettings.h 声明处注释。
// 【入参】name —— 家族名(≤31 字符); path —— 字体文件 SD 绝对路径。
// 【返回值】无; 只改内存, 落盘由调用方 saveToFile()。
void CrossPointSettings::recordSdFontHistory(const char* name, const char* path) {
  if (name == nullptr || name[0] == '\0' || path == nullptr || path[0] == '\0') return;
  // 命中同名条目: 更新路径并整体前移置顶(LRU 最近激活排最前, 列表页按此顺序展示)
  size_t hit = sdFontHistoryCount;
  for (size_t i = 0; i < sdFontHistoryCount; ++i) {
    if (strcmp(sdFontHistory[i].name, name) == 0) {
      hit = i;
      break;
    }
  }
  if (hit < sdFontHistoryCount) {
    SdFontHistoryEntry moved;
    snprintf(moved.name, sizeof(moved.name), "%s", name);
    snprintf(moved.path, sizeof(moved.path), "%s", path);
    for (size_t i = hit; i > 0; --i) sdFontHistory[i] = sdFontHistory[i - 1];
    sdFontHistory[0] = moved;
    return;
  }
  // 新条目: 计数封顶后不再增长(超限挤掉尾部最旧), 其余整体后移腾出队首
  if (sdFontHistoryCount < SD_FONT_HISTORY_MAX) ++sdFontHistoryCount;
  for (size_t i = sdFontHistoryCount - 1; i > 0; --i) sdFontHistory[i] = sdFontHistory[i - 1];
  snprintf(sdFontHistory[0].name, sizeof(sdFontHistory[0].name), "%s", name);
  snprintf(sdFontHistory[0].path, sizeof(sdFontHistory[0].path), "%s", path);
}

int CrossPointSettings::getReaderFontId() const {
  // [2026-11-26 本书样式] 字号走生效值: 本书覆盖激活时 = 本书记录的字号。
  return getReaderFontIdForSize(effFontPointSize());
}

int CrossPointSettings::getReaderFontIdForSize(const uint8_t pt) const {
  // [2026-11-25 阅读菜单"文字设置"] 由 getReaderFontId() 参数化而来: 预览区要按页内暂存
  //   字号(尚未写入 SETTINGS.fontPointSize)解析正文字体 ID, 与正文渲染走完全同一套
  //   SD 解析 + 内置吸附逻辑, 保证"预览所见 = 退出应用后正文所得"。零状态、零分配。
  // Check SD card font first
  // [2026-11-26 本书样式] 本书的字体覆盖优先于全局选择(阅读会话内 getReaderFontId 一律
  //   解析到本书字体 → spec.fontId 正确 → SCT 缓存校验自动失效重建)。解析失败照常
  //   fall through 到全局/内置(与 ensureLoaded 的降级链一致, 双保险)。
  if (bookStyle.active && bookStyle.family[0] != '\0' && sdFontIdResolver) {
    int bookId = sdFontIdResolver(sdFontResolverCtx, bookStyle.family, pt);
    if (bookId != 0) return bookId;
  }
  if (sdFontFamilyName[0] != '\0' && sdFontIdResolver) {
    int id = sdFontIdResolver(sdFontResolverCtx, sdFontFamilyName, pt);
    if (id != 0) return id;
    // Fall through to built-in if SD font not found
  }

  // A built-in family only exists at BUILTIN_READER_POINT_SIZES, so a size
  // carried over from an SD family may not be one of them. ensureLoaded()
  // normally persists the snap; snap again here (without allocating — this runs
  // in the page render loop) so rendering is correct even before it has run.
  const uint8_t snappedPt =
      snapToNearestPointSize(BUILTIN_READER_POINT_SIZES, std::size(BUILTIN_READER_POINT_SIZES), pt);
  const bool sans = (fontFamily == NOTOSANS);
  switch (snappedPt) {
    case 12:
      return sans ? NOTOSANS_12_FONT_ID : NOTOSERIF_12_FONT_ID;
    case 16:
      return sans ? NOTOSANS_16_FONT_ID : NOTOSERIF_16_FONT_ID;
    case 18:
      return sans ? NOTOSANS_18_FONT_ID : NOTOSERIF_18_FONT_ID;
    case 14:
    default:
      return sans ? NOTOSANS_14_FONT_ID : NOTOSERIF_14_FONT_ID;
  }
}
