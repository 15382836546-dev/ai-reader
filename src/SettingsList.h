#pragma once

#include <BoardConfig.h>
#include <HalClock.h>
#include <HalTiltSensor.h>
#include <I18n.h>
#include <SdCardFontRegistry.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "NvsStore.h"  // 开机密码/关机画面按用户要求存于 NVS
#include "KOReaderCredentialStore.h"
#include "ReaderFontSizes.h"
#include "activities/settings/SettingsActivity.h"
#include "util/DictionaryRegistry.h"

// Build the font family setting dynamically. When registry is non-null, SD card fonts
// are appended after the built-in fonts. Otherwise only built-in fonts are listed.
inline SettingInfo buildFontFamilySetting(const SdCardFontRegistry* registry) {
  // Built-in font labels (StrId)
  std::vector<StrId> enumValues = {StrId::STR_NOTO_SERIF, StrId::STR_NOTO_SANS};
  // Runtime string labels for SD card fonts
  std::vector<std::string> enumStringValues;

  // Reserve: first CrossPointSettings::BUILTIN_FONT_COUNT entries use StrId, rest use strings
  if (registry) {
    const auto& families = registry->getFamilies();
    enumStringValues.reserve(families.size());
    std::transform(families.begin(), families.end(), std::back_inserter(enumStringValues),
                   [](const SdCardFontFamilyInfo& f) { return f.name; });
  }

  // Capture the SD font count for the lambdas
  const int sdFontCount = static_cast<int>(enumStringValues.size());

  // Total option count = built-in + SD card families
  // For the combined enumStringValues: we need all entries as strings (built-in names + SD names)
  // The render code checks enumStringValues first, then enumValues. So we build enumStringValues
  // with all options when SD fonts are present.
  std::vector<std::string> allStringValues;
  if (sdFontCount > 0) {
    allStringValues.push_back(I18N.get(StrId::STR_NOTO_SERIF));
    allStringValues.push_back(I18N.get(StrId::STR_NOTO_SANS));
    allStringValues.insert(allStringValues.end(), enumStringValues.begin(), enumStringValues.end());
  }

  SettingInfo s;
  s.nameId = StrId::STR_FONT_FAMILY;
  s.type = SettingType::ENUM;
  s.enumValues = std::move(enumValues);
  s.enumStringValues = std::move(allStringValues);
  s.key = "fontFamily";
  s.category = StrId::STR_CAT_READER;
  s.inTextSettings = true;  // matches the static font-family entry it replaces

  // Capture registry families by copy for the lambdas
  std::vector<std::string> sdFamilyNames;
  if (registry) {
    const auto& families = registry->getFamilies();
    sdFamilyNames.reserve(families.size());
    std::transform(families.begin(), families.end(), std::back_inserter(sdFamilyNames),
                   [](const SdCardFontFamilyInfo& f) { return f.name; });
  }

  s.valueGetter = [sdFamilyNames]() -> uint8_t {
    // If an SD card font is selected, find its index
    if (SETTINGS.sdFontFamilyName[0] != '\0') {
      for (int i = 0; i < static_cast<int>(sdFamilyNames.size()); i++) {
        if (sdFamilyNames[i] == SETTINGS.sdFontFamilyName) {
          return static_cast<uint8_t>(CrossPointSettings::BUILTIN_FONT_COUNT + i);
        }
      }
      // SD font name not found in registry — fall through to built-in
    }
    return SETTINGS.fontFamily < CrossPointSettings::BUILTIN_FONT_COUNT ? SETTINGS.fontFamily : 0;
  };

  s.valueSetter = [sdFamilyNames](uint8_t v) {
    if (v < CrossPointSettings::BUILTIN_FONT_COUNT) {
      SETTINGS.fontFamily = v;
      SETTINGS.sdFontFamilyName[0] = '\0';
    } else {
      int sdIdx = v - CrossPointSettings::BUILTIN_FONT_COUNT;
      if (sdIdx < static_cast<int>(sdFamilyNames.size())) {
        strncpy(SETTINGS.sdFontFamilyName, sdFamilyNames[sdIdx].c_str(), sizeof(SETTINGS.sdFontFamilyName) - 1);
        SETTINGS.sdFontFamilyName[sizeof(SETTINGS.sdFontFamilyName) - 1] = '\0';
      }
    }
  };

  return s;
}

// Build the font size setting dynamically: the options are the point sizes the
// active family actually ships, so an SD family built at 10/12/14 offers three
// sizes and a family built at 8..18 offers six. The selected point size persists
// in SETTINGS.fontPointSize (saved/loaded manually in CrossPointSettings::
// toJson/fromJson — the generic loop skips dynamic entries), while the ENUM
// contract shared with the web UI stays index-based.
inline SettingInfo buildFontSizeSetting(const SdCardFontRegistry* registry) {
  // Captured by copy: getSettingsList() returns by value and the lambdas outlive
  // this call, so they must not reference the registry.
  const std::vector<uint8_t> sizes = readerFontPointSizes(registry, SETTINGS.sdFontFamilyName);

  // "pt" is deliberately not translated — see the matching note in
  // TextSettingsActivity::rebuildSizeList().
  std::vector<std::string> labels;
  labels.reserve(sizes.size());
  for (const uint8_t pt : sizes) {
    labels.push_back(std::to_string(pt) + " pt");
  }

  SettingInfo s;
  s.nameId = StrId::STR_FONT_SIZE;
  s.type = SettingType::ENUM;
  s.enumStringValues = std::move(labels);
  s.key = "fontSize";
  s.category = StrId::STR_CAT_READER;
  s.inTextSettings = true;  // matches the static font-size entry it replaces

  s.valueGetter = [sizes]() -> uint8_t {
    const uint8_t pt = snapToNearestPointSize(sizes, SETTINGS.fontPointSize);
    for (int i = 0; i < static_cast<int>(sizes.size()); i++) {
      if (sizes[i] == pt) return static_cast<uint8_t>(i);
    }
    return 0;
  };

  s.valueSetter = [sizes](uint8_t v) {
    if (v < sizes.size()) SETTINGS.fontPointSize = sizes[v];
  };

  return s;
}

// Build the dictionary selection setting dynamically from the folders discovered
// under /dictionaries. "None" plus one option per dictionary; the selected folder
// name persists in SETTINGS.dictionaryName (saved/loaded manually in
// CrossPointSettings::toJson/fromJson — the generic loop skips dynamic entries).
inline SettingInfo buildDictionarySetting(const std::vector<DictionaryEntry>& dictionaries) {
  std::vector<std::string> folderNames;
  folderNames.reserve(dictionaries.size());
  std::transform(dictionaries.begin(), dictionaries.end(), std::back_inserter(folderNames),
                 [](const DictionaryEntry& d) { return d.name; });

  SettingInfo s;
  s.nameId = StrId::STR_DICTIONARY;
  s.type = SettingType::ENUM;
  s.enumStringValues.reserve(folderNames.size() + 1);
  s.enumStringValues.push_back(I18N.get(StrId::STR_NONE_OPT));
  s.enumStringValues.insert(s.enumStringValues.end(), folderNames.begin(), folderNames.end());
  s.category = StrId::STR_CAT_READER;

  s.valueGetter = [folderNames]() -> uint8_t {
    for (size_t i = 0; i < folderNames.size(); i++) {
      // Compare within the settings field capacity: an over-long folder name is
      // stored truncated, and must still match its list entry.
      if (strncmp(folderNames[i].c_str(), SETTINGS.dictionaryName, sizeof(SETTINGS.dictionaryName) - 1) == 0) {
        return static_cast<uint8_t>(i + 1);
      }
    }
    return 0;  // "None", also when the stored folder no longer exists
  };

  s.valueSetter = [folderNames](uint8_t v) {
    if (v == 0 || v > folderNames.size()) {
      SETTINGS.dictionaryName[0] = '\0';
      return;
    }
    strncpy(SETTINGS.dictionaryName, folderNames[v - 1].c_str(), sizeof(SETTINGS.dictionaryName) - 1);
    SETTINGS.dictionaryName[sizeof(SETTINGS.dictionaryName) - 1] = '\0';
  };

  return s;
}

// Shared settings list used by both the device settings UI and the web settings API.
// Each entry has a key (for JSON API) and category (for grouping).
// ACTION-type entries and entries without a key are device-only.
//
// The static list is constructed exactly once (master's optimization, #1086 +
// #1636) so the per-entry SettingInfo cost is paid once; every call then copies
// it. When an SdCardFontRegistry is supplied AND has SD card fonts installed,
// the font-family entry is replaced in that copy with a registry-aware version.
// The font-size entry is always rebuilt, since its options are point sizes read
// from the active family rather than a fixed enum.
inline std::vector<SettingInfo> getSettingsList(const SdCardFontRegistry* registry = nullptr,
                                                const std::vector<DictionaryEntry>* dictionaries = nullptr) {
  static const std::vector<SettingInfo> baseList = [] {
    std::vector<SettingInfo> v = {
        // --- Display ---
        SettingInfo::Enum(StrId::STR_SLEEP_SCREEN, &CrossPointSettings::sleepScreen,
                          {StrId::STR_DARK, StrId::STR_LIGHT, StrId::STR_CUSTOM, StrId::STR_COVER,
                           StrId::STR_COVER_CUSTOM, StrId::STR_NONE_OPT, StrId::STR_QUICK_RESUME},
                          "sleepScreen", StrId::STR_CAT_DISPLAY),
        SettingInfo::DynamicEnum(
            StrId::STR_POWER_OFF_SCREEN,
            {StrId::STR_POWER_OFF_DEFAULT, StrId::STR_POWER_OFF_AI_LOGO, StrId::STR_POWER_OFF_CUSTOM},
            []() -> uint8_t { return SETTINGS.powerOffScreen; },
            [](uint8_t v) {
              SETTINGS.powerOffScreen = v;
              NvsStore::instance().setPowerOffScreen(v);  // 同步持久化到 NVS
            },
            "powerOffScreen", StrId::STR_CAT_DISPLAY),
        // [2026-09-04] 原 Toggle 无回调、渲染代码也未读该字段 → "无效果"。改为 2 值 DynamicEnum,
        //   getter/setter 复用 SETTINGS.showButtonLabels, setter 额外写 NVS(断电不丢、不依赖 SD), 与
        //   Power-off Screen 同策略; 渲染由 BaseTheme::drawButtonHints 读取 SETTINGS.showButtonLabels 生效。
        SettingInfo::DynamicEnum(
            StrId::STR_SHOW_BUTTON_LABELS,
            {StrId::STR_STATE_OFF, StrId::STR_STATE_ON},
            []() -> uint8_t { return SETTINGS.showButtonLabels ? 1 : 0; },
            [](uint8_t v) {
              SETTINGS.showButtonLabels = v ? 1 : 0;
              NvsStore::instance().setShowButtonLabels(v ? 1 : 0);  // 同步持久化到 NVS
            },
            "showButtonLabels", StrId::STR_CAT_DISPLAY),
        SettingInfo::Enum(StrId::STR_SLEEP_COVER_MODE, &CrossPointSettings::sleepScreenCoverMode,
                          {StrId::STR_FIT, StrId::STR_CROP}, "sleepScreenCoverMode", StrId::STR_CAT_DISPLAY),
        SettingInfo::Enum(StrId::STR_SLEEP_COVER_FILTER, &CrossPointSettings::sleepScreenCoverFilter,
                          {StrId::STR_NONE_OPT, StrId::STR_FILTER_CONTRAST, StrId::STR_INVERTED},
                          "sleepScreenCoverFilter", StrId::STR_CAT_DISPLAY),
        SettingInfo::Enum(StrId::STR_QUICK_RESUME_TIMEOUT, &CrossPointSettings::quickResumeSleepScreen,
                          {StrId::STR_STATE_OFF, StrId::STR_STATE_ON}, "quickResumeSleepScreen",
                          StrId::STR_CAT_DISPLAY),
        SettingInfo::Enum(StrId::STR_HIDE_BATTERY, &CrossPointSettings::hideBatteryPercentage,
                          {StrId::STR_NEVER, StrId::STR_IN_READER, StrId::STR_ALWAYS}, "hideBatteryPercentage",
                          StrId::STR_CAT_DISPLAY),
        SettingInfo::Enum(
            StrId::STR_REFRESH_FREQ, &CrossPointSettings::refreshFrequency,
            {StrId::STR_PAGES_1, StrId::STR_PAGES_5, StrId::STR_PAGES_10, StrId::STR_PAGES_15, StrId::STR_PAGES_30},
            "refreshFrequency", StrId::STR_CAT_DISPLAY),
        SettingInfo::Enum(StrId::STR_UI_THEME, &CrossPointSettings::uiTheme,
                          {StrId::STR_THEME_CLASSIC, StrId::STR_THEME_LYRA, StrId::STR_THEME_LYRA_EXTENDED,
                           StrId::STR_THEME_ROUNDEDRAFF},
                          "uiTheme", StrId::STR_CAT_DISPLAY),
        SettingInfo::Toggle(StrId::STR_SUNLIGHT_FADING_FIX, &CrossPointSettings::fadingFix, "fadingFix",
                            StrId::STR_CAT_DISPLAY),

        // --- Reader ---
        // Built-in font-family entry. Replaced per-call with a registry-aware
        // version when SD fonts are installed.
        SettingInfo::Enum(StrId::STR_FONT_FAMILY, &CrossPointSettings::fontFamily,
                          {StrId::STR_NOTO_SERIF, StrId::STR_NOTO_SANS}, "fontFamily", StrId::STR_CAT_READER)
            .withTextSettings(),
        // Placeholder: the selectable sizes depend on the active font family, so
        // this entry is always replaced by buildFontSizeSetting() below. It only
        // fixes the setting's position in the Reader category.
        SettingInfo::Enum(StrId::STR_FONT_SIZE, nullptr, {}, "fontSize", StrId::STR_CAT_READER).withTextSettings(),
        // [2026-11-26 行距改倍数制] 旧 3 档(紧/常/宽)→ 7 档百分比(0%..+75%)→ 7 档倍数
        //   (1.0 默认 / 1.1 / 1.2 / 1.3 / 1.45 / 1.6 / 1.75)。Enum 值即档位索引(无枚举错位),
        //   行高倍数经 CrossPointSettings::lineCompressionForLevel 统一映射(默认档 = 1.0)。
        //   存档键同步换名 lineSpacingPct → lineSpacingMul(旧键在 fromJson 里一次性迁移,
        //   详见 CrossPointSettings::fromJson 的行距迁移段)。
        SettingInfo::Enum(StrId::STR_LINE_SPACING, &CrossPointSettings::lineSpacingPct,
                          {StrId::STR_LS_MUL_100, StrId::STR_LS_MUL_110, StrId::STR_LS_MUL_120,
                           StrId::STR_LS_MUL_130, StrId::STR_LS_MUL_145, StrId::STR_LS_MUL_160,
                           StrId::STR_LS_MUL_175},
                          "lineSpacingMul", StrId::STR_CAT_READER)
            .withTextSettings(),
        SettingInfo::Value(StrId::STR_SCREEN_MARGIN, &CrossPointSettings::screenMargin,
                           {CrossPointSettings::SCREEN_MARGIN_MIN, CrossPointSettings::SCREEN_MARGIN_MAX,
                            CrossPointSettings::SCREEN_MARGIN_STEP},
                           "screenMargin", StrId::STR_CAT_READER)
            .withTextSettings(),
        // [2026-09-29] 对齐方式仅保留 截断+对齐 / 右对齐 / 左对齐 三项。RIGHT_ALIGN=3 与 LEFT_ALIGN=1 枚举值非连续,
        //   用 DynamicEnum + 索引↔值 映射避免 Enum 直接写索引导致取值错位。索引 0=截断+对齐(JUSTIFIED),
        //   1=右对齐(RIGHT_ALIGN), 2=左对齐(LEFT_ALIGN); getter 把存储值换算成列表索引, setter 把所选索引换算回枚举值。
        //   框架在 Confirm 上按 (cur+1)%total 循环切换三项, 实现 截断+对齐→右对齐→左对齐→截断+对齐(需配合
        //   SettingsActivity.cpp 把 >2 改为 >3, 使 3 项也走循环分支而非弹选项框)。
        SettingInfo::DynamicEnum(
            StrId::STR_PARA_ALIGNMENT, {StrId::STR_ALIGN_TRUNCATE, StrId::STR_ALIGN_RIGHT, StrId::STR_ALIGN_LEFT},
            []() -> uint8_t {
              switch (SETTINGS.paragraphAlignment) {
                case CrossPointSettings::RIGHT_ALIGN: return 1;
                case CrossPointSettings::LEFT_ALIGN: return 2;
                default: return 0;
              }
            },
            [](uint8_t v) {
              switch (v) {
                case 1: SETTINGS.paragraphAlignment = CrossPointSettings::RIGHT_ALIGN; break;
                case 2: SETTINGS.paragraphAlignment = CrossPointSettings::LEFT_ALIGN; break;
                default: SETTINGS.paragraphAlignment = CrossPointSettings::JUSTIFIED; break;
              }
            },
            "paragraphAlignment", StrId::STR_CAT_READER)
            .withTextSettings(),
        // [2026-11-07] 原 embeddedStyle Toggle 行(STR_EMBEDDED_STYLE)已随 EPUB 书籍 CSS
        //   样式布局整体移除 —— 书内 CSS 不再被解析, 设置项失去意义。
        // [2026-11-28] 全局"专注阅读/断句"两行 Toggle 已删除(用户指令"只保留阅读器菜单里面的样式"):
        //   这两个开关只对 EPUB 生效, 且书内文字设置面板的样式页已有每本书独立的开关(写 bookstyle.bin);
        //   全局路径的值会被本书样式遮罩(本书样式 active 时 effFocusReading/effHyphenation 恒取本书值),
        //   设置菜单里改了永不生效 → 只留误导。NVS 字段 focusReadingEnabled/hyphenationEnabled 保留
        //   (本书样式未建档时仍作为生效值来源, Web 设置 API 同源不受影响)。
        // [2026-09-29] 阅读方向仅保留 竖屏 / 反转(竖屏180) 两项: 用 DynamicEnum + 索引↔值 映射,
        //   避免 Enum 直接写索引导致砍掉横屏后索引 1 误写成 LANDSCAPE_CW。getter 把存储值(0/2)换算成列表索引(0/1),
        //   setter 把所选索引(0/1)换算回实际枚举值(0/2)。框架在 setter 后自动 SETTINGS.saveToFile() 持久化。
        SettingInfo::DynamicEnum(
            StrId::STR_ORIENTATION, {StrId::STR_PORTRAIT, StrId::STR_ORIENTATION_INVERTED},
            []() -> uint8_t {
              switch (SETTINGS.orientation) {
                case CrossPointSettings::ORIENTATION::PORTRAIT: return 0;
                case CrossPointSettings::ORIENTATION::INVERTED: return 1;
                default: return 0;
              }
            },
            [](uint8_t v) {
              SETTINGS.orientation = (v == 1) ? CrossPointSettings::ORIENTATION::INVERTED
                                             : CrossPointSettings::ORIENTATION::PORTRAIT;
            },
            "orientation", StrId::STR_CAT_READER),
        SettingInfo::Toggle(StrId::STR_EXTRA_SPACING, &CrossPointSettings::extraParagraphSpacing,
                            "extraParagraphSpacing", StrId::STR_CAT_READER)
            .withTextSettings(),
        SettingInfo::Toggle(StrId::STR_TEXT_AA, &CrossPointSettings::textAntiAliasing, "textAntiAliasing",
                            StrId::STR_CAT_READER)
            .withTextSettings(),
        SettingInfo::Enum(StrId::STR_IMAGES, &CrossPointSettings::imageRendering,
                          {StrId::STR_IMAGES_DISPLAY, StrId::STR_IMAGES_PLACEHOLDER, StrId::STR_IMAGES_SUPPRESS},
                          "imageRendering", StrId::STR_CAT_READER),
        // --- Controls ---
        SettingInfo::Enum(StrId::STR_SIDE_BTN_LAYOUT, &CrossPointSettings::sideButtonLayout,
                          {StrId::STR_PREV_NEXT, StrId::STR_NEXT_PREV, StrId::STR_DISABLED}, "sideButtonLayout",
                          StrId::STR_CAT_CONTROLS),
        SettingInfo::Enum(StrId::STR_TOUCH_READER_CONTROLS, &CrossPointSettings::touchReaderControls,
                          {StrId::STR_STATE_OFF, StrId::STR_STATE_ON}, "touchReaderControls", StrId::STR_CAT_CONTROLS),
        // [2026-09-29] 移除"前置按键跟随方向"开关: 反转(竖屏180)即自动互换 返回↔右键 / 确认↔左键(见 MappedInputManager),
        //   不再需要单独开关。CrossPointSettings::frontButtonFollowOrientation 字段保留(置 0), 兼容旧 NVS 结构体布局。
        SettingInfo::Enum(StrId::STR_LONG_PRESS_BEHAVIOR, &CrossPointSettings::longPressButtonBehavior,
                          {StrId::STR_LONG_PRESS_BEHAVIOR_OFF, StrId::STR_LONG_PRESS_BEHAVIOR_SKIP,
                           StrId::STR_LONG_PRESS_BEHAVIOR_ORIENTATION},
                          "longPressButtonBehavior", StrId::STR_CAT_CONTROLS),
        SettingInfo::Enum(StrId::STR_LONG_PRESS_MENU, &CrossPointSettings::longPressMenuFunction,
                          {StrId::STR_KOSYNC, StrId::STR_DISABLED, StrId::STR_BOOKMARK_OPTION, StrId::STR_DICTIONARY},
                          "longPressMenuFunction", StrId::STR_CAT_CONTROLS),
        SettingInfo::Toggle(StrId::STR_PWR_BTN_FOOTNOTE_BACK, &CrossPointSettings::pwrBtnFootnoteBack,
                            "pwrBtnFootnoteBack", StrId::STR_CAT_CONTROLS),

        // --- System ---
        SettingInfo::Value(
            StrId::STR_POWER_OFF_TIMER, &CrossPointSettings::powerOffTimeoutMinutes,
            {CrossPointSettings::MIN_POWER_OFF_TIMEOUT_MINUTES, CrossPointSettings::MAX_POWER_OFF_TIMEOUT_MINUTES, 1},
            "powerOffTimeoutMinutes", StrId::STR_CAT_SYSTEM),
        SettingInfo::DynamicString(
            StrId::STR_BOOT_PASSWORD,
            [] {
              std::string s;
              return NvsStore::instance().getBootPassword(s) ? s : std::string("");
            },
            [](const std::string& v) {
              if (v.empty())
                NvsStore::instance().clearBootPassword();
              else
                NvsStore::instance().setBootPassword(v);
            },
            "bootPassword", StrId::STR_CAT_SYSTEM),
        SettingInfo::Toggle(StrId::STR_SHOW_HIDDEN_FILES, &CrossPointSettings::showHiddenFiles, "showHiddenFiles",
                            StrId::STR_CAT_SYSTEM),
        SettingInfo::Toggle(StrId::STR_REMOVE_READ_FROM_RECENTS, &CrossPointSettings::removeReadBooksFromRecents,
                            "removeReadBooksFromRecents", StrId::STR_CAT_SYSTEM),
        SettingInfo::Toggle(StrId::STR_MOVE_FINISHED_TO_READ, &CrossPointSettings::moveFinishedToReadFolder,
                            "moveFinishedToReadFolder", StrId::STR_CAT_SYSTEM),

        // OPDS download folder: persisted + web-exposed, but category-less so it
        // is hidden from the on-device Settings screen (edited via OPDS UI).
        SettingInfo::String(StrId::STR_OPDS_DOWNLOAD_FOLDER, &SETTINGS.opdsDownloadFolder[0],
                            sizeof(SETTINGS.opdsDownloadFolder), "opdsDownloadFolder"),
        // OPDS download filename format: persisted + web-exposed, category-less so it
        // is hidden from the on-device Settings screen (cycled from the OPDS UI).
        SettingInfo::Enum(StrId::STR_OPDS_FILENAME_FORMAT, &CrossPointSettings::opdsFilenameFormat,
                          {StrId::STR_FMT_AUTHOR_TITLE, StrId::STR_FMT_TITLE_AUTHOR, StrId::STR_FMT_TITLE},
                          "opdsFilenameFormat"),

        // --- KOReader Sync (web-only, uses KOReaderCredentialStore) ---
        SettingInfo::DynamicString(
            StrId::STR_KOREADER_USERNAME, [] { return KOREADER_STORE.getUsername(); },
            [](const std::string& v) {
              KOREADER_STORE.setCredentials(v, KOREADER_STORE.getPassword());
              KOREADER_STORE.saveToFile();
            },
            "koUsername", StrId::STR_KOREADER_SYNC),
        SettingInfo::DynamicString(
            StrId::STR_KOREADER_PASSWORD, [] { return KOREADER_STORE.getPassword(); },
            [](const std::string& v) {
              KOREADER_STORE.setCredentials(KOREADER_STORE.getUsername(), v);
              KOREADER_STORE.saveToFile();
            },
            "koPassword", StrId::STR_KOREADER_SYNC),
        SettingInfo::DynamicString(
            StrId::STR_SYNC_SERVER_URL, [] { return KOREADER_STORE.getServerUrl(); },
            [](const std::string& v) {
              KOREADER_STORE.setServerUrl(v);
              KOREADER_STORE.saveToFile();
            },
            "koServerUrl", StrId::STR_KOREADER_SYNC),
        SettingInfo::DynamicEnum(
            StrId::STR_DOCUMENT_MATCHING, {StrId::STR_FILENAME, StrId::STR_BINARY},
            [] { return static_cast<uint8_t>(KOREADER_STORE.getMatchMethod()); },
            [](uint8_t v) {
              KOREADER_STORE.setMatchMethod(static_cast<DocumentMatchMethod>(v));
              KOREADER_STORE.saveToFile();
            },
            "koMatchMethod", StrId::STR_KOREADER_SYNC),
        SettingInfo::DynamicEnum(
            StrId::STR_SEND_METADATA, {StrId::STR_STATE_OFF, StrId::STR_STATE_ON},
            [] { return static_cast<uint8_t>(KOREADER_STORE.getSendMetadata()); },
            [](uint8_t v) {
              KOREADER_STORE.setSendMetadata(v != 0);
              KOREADER_STORE.saveToFile();
            },
            "koSendMetadata", StrId::STR_KOREADER_SYNC),
        SettingInfo::DynamicEnum(
            StrId::STR_SYNC_BEHAVIOR, {StrId::STR_ASK_EVERY_TIME, StrId::STR_SMART_SYNC},
            [] { return static_cast<uint8_t>(KOREADER_STORE.getSyncBehavior()); },
            [](uint8_t v) {
              KOREADER_STORE.setSyncBehavior(static_cast<KOReaderSyncBehavior>(v));
              KOREADER_STORE.saveToFile();
            },
            "koSyncBehavior", StrId::STR_KOREADER_SYNC),
        // --- Status Bar Settings (web-only, uses StatusBarSettingsActivity) ---
        SettingInfo::Toggle(StrId::STR_CHAPTER_PAGE_COUNT, &CrossPointSettings::statusBarChapterPageCount,
                            "statusBarChapterPageCount", StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Toggle(StrId::STR_BOOK_PROGRESS_PERCENTAGE, &CrossPointSettings::statusBarBookProgressPercentage,
                            "statusBarBookProgressPercentage", StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Enum(StrId::STR_PROGRESS_BAR, &CrossPointSettings::statusBarProgressBar,
                          {StrId::STR_BOOK, StrId::STR_CHAPTER, StrId::STR_HIDE}, "statusBarProgressBar",
                          StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Enum(StrId::STR_PROGRESS_BAR_THICKNESS, &CrossPointSettings::statusBarProgressBarThickness,
                          {StrId::STR_PROGRESS_BAR_THIN, StrId::STR_PROGRESS_BAR_MEDIUM, StrId::STR_PROGRESS_BAR_THICK},
                          "statusBarProgressBarThickness", StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Enum(StrId::STR_TITLE, &CrossPointSettings::statusBarTitle,
                          {StrId::STR_BOOK, StrId::STR_CHAPTER, StrId::STR_HIDE}, "statusBarTitle",
                          StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Toggle(StrId::STR_BATTERY, &CrossPointSettings::statusBarBattery, "statusBarBattery",
                            StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Enum(StrId::STR_XTC_STATUS_BAR, &CrossPointSettings::xtcStatusBarMode,
                          {StrId::STR_HIDE, StrId::STR_BOTTOM, StrId::STR_TOP}, "xtcStatusBarMode",
                          StrId::STR_CUSTOMISE_STATUS_BAR),
        // Clock entries (web settings only; device UI uses ClockOffsetActivity for the offset).
        // Range 0..104 = quarter-hour steps from UTC-12:00 to UTC+14:00, biased by 48.
        SettingInfo::Enum(StrId::STR_CLOCK, &CrossPointSettings::statusBarClock,
                          {StrId::STR_HIDE, StrId::STR_DIR_LEFT, StrId::STR_DIR_RIGHT}, "statusBarClock",
                          StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Value(StrId::STR_CLOCK_UTC_OFFSET, &CrossPointSettings::clockUtcOffsetQ, {0, 104, 1},
                           "clockUtcOffsetQ", StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Enum(StrId::STR_CLOCK_FORMAT, &CrossPointSettings::clockFormat,
                          {StrId::STR_CLOCK_FORMAT_24H, StrId::STR_CLOCK_FORMAT_12H}, "clockFormat",
                          StrId::STR_CUSTOMISE_STATUS_BAR),
        // Persistence flag for NTP debounce. Resetting from the web UI forces a re-sync
        // on next WiFi connect, which is useful when crossing time zones.
        SettingInfo::Toggle(StrId::STR_CLOCK_SYNCED, &CrossPointSettings::clockHasBeenSynced, "clockHasBeenSynced",
                            StrId::STR_CUSTOMISE_STATUS_BAR),
    };
    // Only show tilt page turn setting when the QMI8658 IMU is present (X3)
    if (halTiltSensor.isAvailable()) {
      // Insert after the long-press menu setting (end of Controls section).
      // 注: 原锚点 STR_SHORT_PWR_BTN 已随"短按电源键"设置取消而移除, 改锚到 STR_LONG_PRESS_MENU。
      for (auto it = v.begin(); it != v.end(); ++it) {
        if (it->nameId == StrId::STR_LONG_PRESS_MENU) {
          v.insert(it + 1, SettingInfo::Enum(StrId::STR_TILT_PAGE_TURN, &CrossPointSettings::tiltPageTurn,
                                             {StrId::STR_STATE_OFF, StrId::STR_NORMAL, StrId::STR_INVERTED},
                                             "tiltPageTurn", StrId::STR_CAT_CONTROLS));
          break;
        }
      }
    }
    return v;
  }();

  std::vector<SettingInfo> v = baseList;
  if (!BoardConfig::hasTouch()) {
    v.erase(std::remove_if(v.begin(), v.end(),
                           [](const SettingInfo& s) { return s.nameId == StrId::STR_TOUCH_READER_CONTROLS; }),
            v.end());
  }
  if (BoardConfig::hasTouch()) {
    v.erase(std::remove_if(v.begin(), v.end(),
                            [](const SettingInfo& s) {
                              return s.nameId == StrId::STR_SUNLIGHT_FADING_FIX;
                            }),
            v.end());
  }
  if (BoardConfig::isE39P1()) {
    // e39p1 锁定"线框选中"主题(LYRA):隐藏主题切换入口,用户不可切换
    v.erase(std::remove_if(v.begin(), v.end(),
                           [](const SettingInfo& s) { return s.nameId == StrId::STR_UI_THEME; }),
            v.end());
  }
  if (registry && registry->getFamilyCount() > 0) {
    auto it = std::find_if(v.begin(), v.end(), [](const SettingInfo& s) { return s.nameId == StrId::STR_FONT_FAMILY; });
    if (it != v.end()) {
      *it = buildFontFamilySetting(registry);
    }
  }
  {
    // Unconditional: even with no SD fonts installed the sizes come from the
    // built-in family rather than a fixed Small/Medium/Large/XL enum.
    auto it = std::find_if(v.begin(), v.end(), [](const SettingInfo& s) { return s.nameId == StrId::STR_FONT_SIZE; });
    if (it != v.end()) {
      *it = buildFontSizeSetting(registry);
    }
  }
  if (dictionaries && !dictionaries->empty()) {
    // Insert at the end of the Reader category (just before the first Controls entry).
    auto it =
        std::find_if(v.begin(), v.end(), [](const SettingInfo& s) { return s.category == StrId::STR_CAT_CONTROLS; });
    v.insert(it, buildDictionarySetting(*dictionaries));
  }

  // Hide specific settings entries from the device settings UI (user request, 2026-08-01).
  // The underlying fields stay in CrossPointSettings (and keep their last value); they
  // simply won't appear in the settings list — and therefore also not in the web API.
  {
    static const StrId kHiddenSettings[] = {
        StrId::STR_SLEEP_COVER_FILTER,             // 休眠封面滤镜
        StrId::STR_QUICK_RESUME_TIMEOUT,           // 快速恢复超时
        StrId::STR_REFRESH_FREQ,                   // 刷新频率
        StrId::STR_EXTRA_SPACING,                  // 额外段落间距
        StrId::STR_TOUCH_READER_CONTROLS,          // 触摸阅读控制
        StrId::STR_LONG_PRESS_BEHAVIOR,            // 长按行为
        StrId::STR_LONG_PRESS_MENU,                // 长按菜单
        StrId::STR_TILT_PAGE_TURN,                 // 倾斜翻页
        StrId::STR_DICTIONARY,                     // 词典
        StrId::STR_SHOW_HIDDEN_FILES,              // 显示隐藏文件 (用户 2026-08-12 隐藏)
        StrId::STR_UI_THEME,                       // UI 主题 (e39p1 已锁主题;用户 2026-08-12 隐藏,扩展到全 board)
    };
    v.erase(std::remove_if(v.begin(), v.end(),
                           [&](const SettingInfo& s) {
                             for (const StrId id : kHiddenSettings) {
                               if (s.nameId == id) return true;
                             }
                             return false;
                           }),
            v.end());
  }

  return v;
}

// Device UI settings: the exact 12 items shown in the screenshot (2026-08-13; 2026-08-19 removed Sleep Time).
// These are surfaced as a single flat list; categories are ignored by the device UI.
inline std::vector<SettingInfo> getDeviceSettingsList() {
  std::vector<SettingInfo> v;
  v.reserve(20);  // [2026-09-04] 12 项基础设置 + 迁入的 9 项(Scan QR + Sync/App 8 项)
  // [2026-09-10] +1: 用户要求在 Scan QR 之上加语言入口(EN/ZH/JP 三选), 共 13 项。

  // [2026-09-10] 语言入口: 用户要求"在 Scan QR 之上展示语言设置", 三种语言 UI
  //   (English / 简体中文 / 日本語) 由 LanguageSelectActivity 展示。值列显示当前语种名。
  v.push_back(SettingInfo::Action(StrId::STR_LANGUAGE, SettingAction::Language));
  // [2026-09-04] 首页改 2x2(仅保留 Book / Folders / Settings / Cloud), 原首页的 Scan QR 与
  //   Sync/App 二级页(SyncAppActivity)整体迁入本列表 —— 见文件末尾的 "Sync / App" 分组。
  //   (历史: 2026-08 曾为 2x2 精简迁入过一次, 2026-08-29 随首页恢复 3x2 而移除; 本次为再次迁入。)
  // [2026-09-04 改] Scan QR 提前到列表第 1 位; 新增 "Transfer Methods" 聚合并置于第 2 位(点击弹
  //   OptionPopup 子菜单: Phone/Computer/Other Transfer, 三者不再单列)。
  // 1. Scan QR —— 原首页第 3 格(设备配对二维码); 点击跳转 VRCodeActivity。
  v.push_back(SettingInfo::Action(StrId::STR_HOME_SCAN_QR, SettingAction::ScanQr));
  // [2026-10-31] 扫码重新配网: 与"扫码绑定设备"逻辑完全一致(同进 VRCodeActivity、同 QR+BLE 流程、同 ":wifiReset"
  //   二维码后缀), 仅入口文案(STR_HOME_SCAN_QR_RECONFIG)与进入后的页标题(STR_QR_RECONFIG_TITLE)不同。
  //   置于"扫码绑定设备"正下方(用户要求); 手机 App 据 ":wifiReset" 后缀识别"需重置网络后重配"。
  v.push_back(SettingInfo::Action(StrId::STR_HOME_SCAN_QR_RECONFIG, SettingAction::ScanQrReconfig));
  // 2. Transfer Methods —— 聚合三种传书入口, 点击弹 OptionPopup 子菜单(保留背景, 不整屏白)。
  v.push_back(SettingInfo::Action(StrId::STR_TRANSFER_METHODS, SettingAction::TransferMethods));
  // 2.5 Voice to text —— [2026-11-19] 语音转文字(用户指定放"传输方式"正下方, 0-based 索引 4):
  //   点击进 VoiceRecorderActivity(录音→WAV 落 SD→3 秒分段→ASR 转写), startActivityForResult
  //   栈内返回(Back 回设置页, 不走静默重启路由 —— 本页无 BLE/无大缓冲建栈, 非重内存事件)。
  //   [2026-11-19 隐藏] 用户指令"语音转文字先隐藏": 注释掉本注册即从设置列表消失
  //   (与 2026-10-28 隐藏"清除缓存"同款做法); 恢复方法 = 取消下一行注释。
  //   ⚠️ 注释里的文案 ID 不要写成 STR_ 前缀字面量 —— gen_i18n.py 扫描源码不认注释,
  //   会把注释里的 ID 当成真实引用, 一旦 yaml 删了对应 key 就报 "used but missing"。
  // v.push_back(SettingInfo::Action(/*voice-to-text 文案 ID*/, SettingAction::VoiceToText));
  // 3. Wi-Fi (恢复最开头位置, 进入 Wi-Fi 连接界面)
  v.push_back(SettingInfo::Action(StrId::STR_WIFI, SettingAction::Wifi));
  // [2026-09-04] Saved Networks 移到 Wi-Fi 正下方(用户要求): 进入已保存 Wi-Fi 列表, 可点切换。
  v.push_back(SettingInfo::Action(StrId::STR_SYNC_SAVED_NETWORKS_HEADER, SettingAction::SyncSavedNetworks));
  // [2026-08-19] 移除 "Sleep Time" 设置项: TESTMODE 编译期强制 sleepTimeoutMinutes=31(永不休眠),
  //   该设置在 UI 上无意义且不可改, 故从设备设置列表中删除(对应代码路径 openSleepTimeoutPicker 变为死分支, 无害)。
  // 4. Power-off Timer
  v.push_back(SettingInfo::Value(StrId::STR_POWER_OFF_TIMER, &CrossPointSettings::powerOffTimeoutMinutes,
                                 {CrossPointSettings::MIN_POWER_OFF_TIMEOUT_MINUTES,
                                  CrossPointSettings::MAX_POWER_OFF_TIMEOUT_MINUTES, 1},
                                 "powerOffTimeoutMinutes"));
  // 4. Power-off Screen —— [2026-12-02 隐藏] 用户指令"设置里的关机壁纸选项隐藏, 功能保留":
  //   设备设置菜单不再展示本条目(手动 Default/Logo/Custom 切换入口取消)。新行为二态化:
  //   从没设过壁纸 = Default(默认封面); 文件浏览器/图片查看器里"设为关机壁纸"成功后会
  //   自动把 powerOffScreen 写成 Custom(见 FileBrowserActivity / ImageViewerActivity),
  //   之后就一直是壁纸模式, 无需也无处手动切换。恢复方法 = 取消下一行注释
  //   (⚠️ 取消后其后的 FontUpdate/SystemUpdate 索引会 +1, 需同步回改 main.cpp 的 18/17)。
  //   Web 设置 API(getSettingsList)里的同名条目保留, 手机 App 读写不受影响。
  // v.push_back(SettingInfo::DynamicEnum(
  //     StrId::STR_POWER_OFF_SCREEN,
  //     {StrId::STR_POWER_OFF_DEFAULT, StrId::STR_POWER_OFF_AI_LOGO, StrId::STR_POWER_OFF_CUSTOM},
  //     []() -> uint8_t { return SETTINGS.powerOffScreen; },
  //     [](uint8_t v) {
  //       SETTINGS.powerOffScreen = v;
  //       NvsStore::instance().setPowerOffScreen(v);  // 同步持久化到 NVS
  //     },
  //     "powerOffScreen"));
  // 5. Read Progress bar
  v.push_back(SettingInfo::Enum(StrId::STR_READ_PROGRESS_BAR, &CrossPointSettings::statusBarProgressBar,
                                {StrId::STR_BOOK, StrId::STR_CHAPTER, StrId::STR_HIDE}, "statusBarProgressBar"));
  // 6. Show Button Labels —— 2 值 DynamicEnum, setter 落 NVS(与 getSettingsList 同实现, 见上)
  v.push_back(SettingInfo::DynamicEnum(
      StrId::STR_SHOW_BUTTON_LABELS,
      {StrId::STR_STATE_OFF, StrId::STR_STATE_ON},
      []() -> uint8_t { return SETTINGS.showButtonLabels ? 1 : 0; },
      [](uint8_t v) {
        SETTINGS.showButtonLabels = v ? 1 : 0;
        NvsStore::instance().setShowButtonLabels(v ? 1 : 0);  // 同步持久化到 NVS
      },
      "showButtonLabels"));
  // [2026-10-29] 隐藏"英文断行"(End of English): 用户要求从设备设置菜单移除该入口(仅隐藏, 字段保留);
  //   实际生效处见 CrossPointSettings::readerRenderSpec 对 hyphenationEnabled 的注释(该值已关闭 → 不生效)。
  // 7. End of English (device UI name for English hyphenation/end-of-line breaking)
  // v.push_back(SettingInfo::Enum(StrId::STR_END_OF_ENGLISH, &CrossPointSettings::hyphenationEnabled,
  //                               {StrId::STR_END_OF_ENGLISH_OFF, StrId::STR_END_OF_ENGLISH_ALIGNMENT_ONLY},
  //                               "hyphenationEnabled"));
  // 8. Upload Book Progress —— [2026-10-26] 阅读进度上传开关(用户指定放在 End of English 正下方)。
  //    默认 0=Off; 确认键每按一次在 Off/On 间循环(与 Show Button Labels 同款 DynamicEnum 交互)。
  //    setter 立即落 NVS(setUploadBookProgress); 闸门在 ReadProgressReporter 提交点判定处。
  v.push_back(SettingInfo::DynamicEnum(
      StrId::STR_UPLOAD_BOOK_PROGRESS, {StrId::STR_STATE_OFF, StrId::STR_STATE_ON},
      []() -> uint8_t { return SETTINGS.uploadBookProgress ? 1 : 0; },
      [](uint8_t v) {
        SETTINGS.uploadBookProgress = v ? 1 : 0;
        NvsStore::instance().setUploadBookProgress(v);  // 作用: 立即持久化到 NVS(断电不丢, 与按键标签开关同策略)
      },
      "uploadBookProgress"));
  // 9. Customize Main Button / 10. Swap Side Buttons
  // [2026-11-24 JLX 定制隐藏] env:e39p1_jlx(-DE39P1_JLX)的设备设置菜单剔除"自定义主键"与
  //   "交换侧键"两项(用户指令); 其它 env(未定义 E39P1_JLX)原样保留 —— 与 TXT/EPUB 阅读菜单
  //   隐藏 Go To 的 #ifndef E39P1_JLX 守卫同款做法。仅裁剪设备 UI 入口: 底层字段
  //   (frontButton* 重映射 / sideButtonLayout)、Web 设置 API、NVS 持久化均不受影响;
  //   恢复出厂(SETTINGS.resetToDefaults + NVS 全清)仍会把这两项复位回默认值。
#ifndef E39P1_JLX
  v.push_back(SettingInfo::Action(StrId::STR_CUSTOMIZE_MAIN_BUTTON, SettingAction::RemapFrontButtons));
  v.push_back(SettingInfo::Enum(StrId::STR_SWAP_SIDE_BUTTONS, &CrossPointSettings::sideButtonLayout,
                                {StrId::STR_PREV_NEXT, StrId::STR_NEXT_PREV, StrId::STR_DISABLED},
                                "sideButtonLayout"));
#endif  // E39P1_JLX
  // [2026-10-27] 编译期守卫: -DE39P1_NO_ROPWD(env:e39p1_no_ropwd)在设备设置菜单剔除"阅读方向旋转"与
  //   "开机密码"两项; 宏未定义时(e39p1 及所有其它 env)原样保留 —— 与"其他保持一致"的诉求互补。
  //   守卫只裁剪设备 UI 列表条目, 不触碰 Web 设置 API(getSettingsList)、NVS 持久化与开机方向应用逻辑。
#ifndef E39P1_NO_ROPWD
  // 11. Rotation —— [2026-09-29] 仅保留 竖屏 / 反转(竖屏180) 两项, 同阅读器设置(见上方 STR_ORIENTATION):
  //   DynamicEnum + 索引↔值 映射, 框架 setter 后自动 SETTINGS.saveToFile() 持久化。
  v.push_back(SettingInfo::DynamicEnum(
      StrId::STR_ROTATION, {StrId::STR_PORTRAIT, StrId::STR_ORIENTATION_INVERTED},
      []() -> uint8_t {
        switch (SETTINGS.orientation) {
          case CrossPointSettings::ORIENTATION::PORTRAIT: return 0;
          case CrossPointSettings::ORIENTATION::INVERTED: return 1;
          default: return 0;
        }
      },
      [](uint8_t v) {
        SETTINGS.orientation = (v == 1) ? CrossPointSettings::ORIENTATION::INVERTED
                                       : CrossPointSettings::ORIENTATION::PORTRAIT;
      },
      "orientation"));
  // 11. Boot password
  v.push_back(SettingInfo::Action(StrId::STR_BOOT_PASSWORD, SettingAction::BootPassword));
#endif  // E39P1_NO_ROPWD
  // 12. Clear cache —— [2026-10-28] 用户要求从设置菜单隐藏"清除缓存": 注释掉本注册即整条从
  //   getSettingsList() 移除 → 设备端 e-ink 设置列表 与 Web 设置 API(同源 getSettingsList) 均不再出现该条目。
  //   执行页 ClearCacheActivity / SettingsActivity::case ClearCache / enum SettingAction::ClearCache 暂保留
  //   (死路径, 无副作用); 如需彻底删除再清理对应 case 与源文件、并移出 enum。
  // v.push_back(SettingInfo::Action(StrId::STR_CLEAR_CACHE, SettingAction::ClearCache));
  // 13. Factory Reset —— [2026-10-26] 恢复出厂设置(用户指定放 Clear Cache 正下方):
  //     全删 /.aireader/(索引+最近阅读+进度+书签+各配置)+ NVS 全清(含 rc_*/rt_*)+ 设置回默认 +
  //     Wi-Fi 凭据清空, 完成后自动重启。用户书籍(/Cloud/Book/ 等)与字体(/fonts、/.fonts)保留。
  v.push_back(SettingInfo::Action(StrId::STR_FACTORY_RESET, SettingAction::FactoryReset));

  // --- [2026-09-04] Sync / App 分组: 由首页 Sync/App 二级页(SyncAppActivity)整体迁入 ---
  //   均为 Action 项: 点击即 startActivityForResult 跳转, 返回键回到设置页。
  // [2026-09-04 改] Scan QR 已提前至列表第 1 位(见上方), 此处不再单列。
  // [2026-09-04 改] Connect Network 已从设置列表移除(与上方 Wi-Fi 重复, 用户要求);
  //   Saved Networks 已移到 Wi-Fi 正下方(上方第 4 位); SD Bluetooth Transfer 已并入上方
  //   第 2 位 "Transfer Methods" OptionPopup 子菜单(第 4 项)。三者此处均不再作为独立列表项。
  // App Guide —— 复用闲置 StrId STR_SYNC_APP_SETUP("App Download / Pairing / Bluetooth Setup");
  //     该 key 在原 AppGuideActivity 改造后已无人引用, 语义与本项一致, 故无需新增 StrId。
  v.push_back(SettingInfo::Action(StrId::STR_SYNC_APP_SETUP, SettingAction::SyncAppGuide));
  // My Fonts [2026-11-23] —— 用户要求加在 Font Update 之前: 已激活字体历史列表(名字+路径),
  //   点击一键切换(原地激活, 即时生效不重启)。
  v.push_back(SettingInfo::Action(StrId::STR_MY_FONTS, SettingAction::MyFonts));
  // Font Update [2026-11-10] —— 用户要求加在 System Update 之前: 云端字体更新入口。
  v.push_back(SettingInfo::Action(StrId::STR_FONT_UPDATE, SettingAction::FontUpdate));
  // System Update
  v.push_back(SettingInfo::Action(StrId::STR_SYNC_SYSTEM_UPDATE, SettingAction::SyncSystemUpdate));

  return v;
}
