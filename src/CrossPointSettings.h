#pragma once
#include <ArduinoJson.h>
#include <Epub/ReaderRenderSpec.h>
#include <PersistableStore.h>

#include <cstdint>

class CrossPointSettings : public PersistableStore<CrossPointSettings> {
 private:
  // Private constructor for singleton
  CrossPointSettings() = default;

  friend class PersistableStore<CrossPointSettings>;

 public:
  enum SLEEP_SCREEN_MODE {
    DARK = 0,
    LIGHT = 1,
    CUSTOM = 2,
    COVER = 3,
    COVER_CUSTOM = 4,
    BLANK = 5,
    QUICK_RESUME = 6,
    SLEEP_SCREEN_MODE_COUNT
  };
  enum SLEEP_SCREEN_COVER_MODE { FIT = 0, CROP = 1, SLEEP_SCREEN_COVER_MODE_COUNT };
  enum SLEEP_SCREEN_COVER_FILTER {
    NO_FILTER = 0,
    BLACK_AND_WHITE = 1,
    INVERTED_BLACK_AND_WHITE = 2,
    SLEEP_SCREEN_COVER_FILTER_COUNT
  };

  enum STATUS_BAR_PROGRESS_BAR {
    BOOK_PROGRESS = 0,
    CHAPTER_PROGRESS = 1,
    HIDE_PROGRESS = 2,
    STATUS_BAR_PROGRESS_BAR_COUNT
  };
  enum STATUS_BAR_PROGRESS_BAR_THICKNESS {
    PROGRESS_BAR_THIN = 0,
    PROGRESS_BAR_NORMAL = 1,
    PROGRESS_BAR_THICK = 2,
    STATUS_BAR_PROGRESS_BAR_THICKNESS_COUNT
  };
  enum STATUS_BAR_TITLE { BOOK_TITLE = 0, CHAPTER_TITLE = 1, HIDE_TITLE = 2, STATUS_BAR_TITLE_COUNT };
  enum XTC_STATUS_BAR_MODE {
    XTC_STATUS_BAR_HIDE = 0,
    XTC_STATUS_BAR_BOTTOM = 1,
    XTC_STATUS_BAR_TOP = 2,
    XTC_STATUS_BAR_MODE_COUNT
  };

  enum STATUS_BAR_CLOCK_MODE { STATUS_BAR_CLOCK_HIDE = 0, STATUS_BAR_CLOCK_RIGHT = 1, STATUS_BAR_CLOCK_LEFT = 2 };

  enum ORIENTATION {
    PORTRAIT = 0,       // 480x800 logical coordinates (current default)
    LANDSCAPE_CW = 1,   // 800x480 logical coordinates, rotated 180° (swap top/bottom)
    INVERTED = 2,       // 480x800 logical coordinates, inverted
    LANDSCAPE_CCW = 3,  // 800x480 logical coordinates, native panel orientation
    ORIENTATION_COUNT
  };

  // Front button layout options (legacy)
  // Default: Back, Confirm, Left, Right
  // Swapped: Left, Right, Back, Confirm
  enum FRONT_BUTTON_LAYOUT {
    BACK_CONFIRM_LEFT_RIGHT = 0,
    LEFT_RIGHT_BACK_CONFIRM = 1,
    LEFT_BACK_CONFIRM_RIGHT = 2,
    BACK_CONFIRM_RIGHT_LEFT = 3,
    FRONT_BUTTON_LAYOUT_COUNT
  };

  // Front button hardware identifiers (for remapping)
  enum FRONT_BUTTON_HARDWARE {
    FRONT_HW_BACK = 0,
    FRONT_HW_CONFIRM = 1,
    FRONT_HW_LEFT = 2,
    FRONT_HW_RIGHT = 3,
    FRONT_BUTTON_HARDWARE_COUNT
  };

  // Side button layout options
  // Default: Up = Previous, Down = Next
  enum SIDE_BUTTON_LAYOUT { PREV_NEXT = 0, NEXT_PREV = 1, SIDE_BUTTONS_DISABLED = 2, SIDE_BUTTON_LAYOUT_COUNT };

  // Font family options (built-in fonts only; SD card fonts use sdFontFamilyName)
  enum FONT_FAMILY { NOTOSERIF = 0, NOTOSANS = 1, FONT_FAMILY_COUNT };
  static constexpr uint8_t LEGACY_OPENDYSLEXIC = 2;
  static constexpr uint8_t BUILTIN_FONT_COUNT = FONT_FAMILY_COUNT;
  // Reader font size is a point size, not an enum slot — see fontPointSize.
  // Legacy 1.4-and-earlier files stored a 0..3 SMALL/MEDIUM/LARGE/EXTRA_LARGE
  // slot; fromJson() folds that range up (see LEGACY_FONT_SIZE_MAX).
  static constexpr uint8_t LEGACY_FONT_SIZE_MAX = 3;
  // [2026-08-19 用户需求] 阅读页字号调大一档: 默认 14pt → 16pt(档位 {12,14,16,18} 内)
  // [2026-11-23 用户指令] 16pt → 14pt: 12pt 汉字 2bpp 量化笔画粘连不可读(kMinCjkPointSize=14 的
  //   实测依据)且无 12 号 .cpfont, 14pt 是可行的最小档。字宽 ~45px→~39px, 配合行数封顶 11→12
  //   (见 ChapterHtmlSlimParser/TxtReaderActivity), 每页 ~187 字 → ~228 字。钉死机制不变:
  //   fromJson/snapFontPointSizeTo 每次开机强制纠正到本值, 字号不会漂移。
  static constexpr uint8_t DEFAULT_FONT_POINT_SIZE = 14;
  enum LINE_COMPRESSION { TIGHT = 0, NORMAL = 1, WIDE = 2, LINE_COMPRESSION_COUNT };
  enum PARAGRAPH_ALIGNMENT {
    JUSTIFIED = 0,
    LEFT_ALIGN = 1,
    CENTER_ALIGN = 2,
    RIGHT_ALIGN = 3,
    BOOK_STYLE = 4,
    PARAGRAPH_ALIGNMENT_COUNT
  };

  // Auto-sleep timeout options (in minutes)
  enum SLEEP_TIMEOUT {
    SLEEP_1_MIN = 0,
    SLEEP_5_MIN = 1,
    SLEEP_10_MIN = 2,
    SLEEP_15_MIN = 3,
    SLEEP_30_MIN = 4,
    SLEEP_TIMEOUT_COUNT
  };

  // E-ink refresh frequency (pages between full refreshes)
  enum REFRESH_FREQUENCY {
    REFRESH_1 = 0,
    REFRESH_5 = 1,
    REFRESH_10 = 2,
    REFRESH_15 = 3,
    REFRESH_30 = 4,
    REFRESH_FREQUENCY_COUNT
  };

  // Short power button press actions
  enum SHORT_PWRBTN { IGNORE = 0, SLEEP = 1, PAGE_TURN = 2, FORCE_REFRESH = 3, FOOTNOTES = 4, CONFIRM = 5, SHORT_PWRBTN_COUNT };

  // Power-off screen shown when the device shuts down (设置存于 NVS, 见 NvsStore)
  //   POWER_OFF_DEFAULT —— [2026-08-29 修订] 显示内置默认封面图(552x768 1bpp, src/images/DefaultPowerOffCover.h);
  //                       之前是"整屏涂黑", 现改为显示 defaultcover.png, 不再保留旧行为
  //   POWER_OFF_AI_LOGO —— 显示 AI-Reader Logo(logo.png 若存在则用该文件, 否则用内置 Logo120)
  //   POWER_OFF_CUSTOM  —— 优先显示用户在文件浏览器里指定的那张图(NVS poffwp 键),
  //                       无记录回退到 /cloud/poweroffscreen/screen.png, 都没有则黑屏
  enum POWER_OFF_SCREEN { POWER_OFF_DEFAULT = 0, POWER_OFF_AI_LOGO = 1, POWER_OFF_CUSTOM = 2, POWER_OFF_SCREEN_COUNT };

  // Long-press Confirm action while reading an EPUB. The setting cycles through these values.
  // Persisted in settings.json by index: any new function (e.g. dictionary, bookmark) MUST use a
  // value >= 2 and be appended at the END of the enumValues array in SettingsList.h, otherwise the
  // stored indices shift and existing saves are silently misinterpreted.
  enum LONG_PRESS_MENU_FUNCTION {
    LP_MENU_KOSYNC = 0,
    LP_MENU_DISABLED = 1,
    LP_MENU_BOOKMARK = 2,
    LP_MENU_DICTIONARY = 3,
    LONG_PRESS_MENU_FUNCTION_COUNT
  };

  // Hide battery percentage
  enum HIDE_BATTERY_PERCENTAGE { HIDE_NEVER = 0, HIDE_READER = 1, HIDE_ALWAYS = 2, HIDE_BATTERY_PERCENTAGE_COUNT };

  // Page turn button long press behavior
  enum LONG_PRESS_BUTTON_BEHAVIOR {
    OFF = 0,
    CHAPTER_SKIP = 1,
    ORIENTATION_CHANGE = 2,
    LONG_PRESS_BUTTON_BEHAVIOR_COUNT
  };

  // UI Theme
  enum UI_THEME { CLASSIC = 0, LYRA = 1, LYRA_3_COVERS = 2, ROUNDEDRAFF = 3 };

  // Image rendering in EPUB reader
  enum IMAGE_RENDERING { IMAGES_DISPLAY = 0, IMAGES_PLACEHOLDER = 1, IMAGES_SUPPRESS = 2, IMAGE_RENDERING_COUNT };

  enum TILT_PAGE_TURN { TILT_OFF = 0, TILT_NORMAL = 1, TILT_NVERTED = 2, TILT_PAGE_TURN_COUNT };

  enum TOUCH_READER_CONTROLS { TOUCH_READER_OFF = 0, TOUCH_READER_ON = 1, TOUCH_READER_CONTROLS_COUNT };

  enum QUICK_RESUME_SLEEP_SCREEN {
    QUICK_RESUME_NEVER = 0,
    QUICK_RESUME_AFTER_TIMEOUT = 1,
    QUICK_RESUME_SLEEP_SCREEN_COUNT
  };

  // Sleep screen settings
  uint8_t sleepScreen = DARK;
  // Sleep screen cover mode settings
  uint8_t sleepScreenCoverMode = FIT;
  // Sleep screen cover filter
  uint8_t sleepScreenCoverFilter = NO_FILTER;
  // Status bar settings
  uint8_t statusBarChapterPageCount = 1;
  uint8_t statusBarBookProgressPercentage = 1;
  uint8_t statusBarProgressBar = HIDE_PROGRESS;
  uint8_t statusBarProgressBarThickness = PROGRESS_BAR_NORMAL;
  uint8_t statusBarTitle = CHAPTER_TITLE;
  uint8_t statusBarBattery = 1;
  uint8_t xtcStatusBarMode = XTC_STATUS_BAR_HIDE;
  // Clock display in status bar (X3 only, requires DS3231 RTC)
  uint8_t statusBarClock = STATUS_BAR_CLOCK_HIDE;
  // Clock UTC offset in quarter-hour steps, biased by 48 so it fits in uint8_t.
  // Value 48 = UTC+0, 0 = UTC-12:00, 104 = UTC+14:00.
  // Quarter-hour granularity supports oddball zones like Nepal (+5:45) and Chatham (+12:45).
  uint8_t clockUtcOffsetQ = 48;
  // Clock display format: 0 = 24-hour, 1 = 12-hour
  uint8_t clockFormat = 0;
  // Set once an NTP sync succeeds. Used to skip re-syncing on every WiFi connect.
  // Resetting to 0 (e.g. via the web UI) forces a re-sync on next WiFi connect.
  uint8_t clockHasBeenSynced = 0;
  // Text rendering settings
  uint8_t extraParagraphSpacing = 1;
  uint8_t textAntiAliasing = 1;
  // Short power button click behaviour
  uint8_t shortPwrBtn = IGNORE;
  // EPUB reading orientation settings
  // 0 = portrait (default), 1 = landscape clockwise, 2 = inverted, 3 = landscape counter-clockwise
  uint8_t orientation = PORTRAIT;
  // Button layouts (front layout retained for migration only)
  uint8_t frontButtonLayout = BACK_CONFIRM_LEFT_RIGHT;
  uint8_t sideButtonLayout = PREV_NEXT;
  uint8_t frontButtonFollowOrientation = 0;
  // Front button remap (logical -> hardware)
  // Used by MappedInputManager to translate logical buttons into physical front buttons.
  uint8_t frontButtonBack = FRONT_HW_BACK;
  uint8_t frontButtonConfirm = FRONT_HW_CONFIRM;
  uint8_t frontButtonLeft = FRONT_HW_LEFT;
  uint8_t frontButtonRight = FRONT_HW_RIGHT;
  // Reader font settings
  uint8_t fontFamily = NOTOSERIF;
  // Point size of the reader font. Only sizes the active family actually ships
  // are selectable; SdCardFontSystem::ensureLoaded() snaps this to the nearest
  // available size (and persists the snap) whenever the family changes.
  uint8_t fontPointSize = DEFAULT_FONT_POINT_SIZE;
  // [2026-11-26 用户指令"行距改成倍数, 1.0 是默认, 后面是递增的倍数"] 行距档位 0..6 →
  //   行高倍数 1.0(默认) / 1.1 / 1.2 / 1.3 / 1.45 / 1.6 / 1.75。倍数 = 行高 ÷ 字体自然行高。
  //   旧档是"额外间距百分比"(0/10/20/30/45/60/75, 经 (100+pct)/120 换算成压缩系数),
  //   现在直接用倍数本身: 1.0 = 字体自然行高, 恰好等于旧默认档(+20% → 1.0)的手感 ——
  //   未改过行距的用户升级后完全无感。旧档位索引 → 新档位索引的换算见
  //   migrateLineSpacingLevel()(NVS 换键迁移 + 本书 sidecar 版本迁移各调一次)。
  //   生效链: getReaderLineCompression() → readerRenderSpec().lineCompression → TXT 行步进 / EPUB
  //   Section .bin 头校验(系数变化自动触发章节缓存重建), TXT 索引头自 v8 起记录本值。
  static constexpr uint8_t LINE_SPACING_LEVELS = 7;  // 档位数
  static constexpr uint8_t LINE_SPACING_DEFAULT = 0; // 1.0 倍(默认档)
  uint8_t lineSpacingPct = LINE_SPACING_DEFAULT;
  // [2026-11-25 v5·版式补齐] 词间距/字间距/段落缩进(截图 7 行版式列表)。
  //   [2026-11-26 用户指令"文字设置里的布局的词间距不要了, 移除掉, 不要生效"] 词间距项已从
  //   文字设置面板删除 → 本字段【不再生效】, 恒为中性 50(= 空格宽 1.0×, 引擎侧见 100 直接
  //   返回原宽)。字段本身保留: TXT 索引缓存头 / EPUB Section 头都记了它, 删字段会改磁盘格式。
  uint8_t wordSpacingPct = 50;
  //   字间距: 每个字符之间额外加 N 像素(0..4, 默认 0 = 现状)。仅 TXT 阅读器生效。
  uint8_t letterSpacingPx = 0;
  //   段落缩进: 每段首行缩进 N 个汉字宽(0/2/4/6/8, 默认 4); 首行已有前导空白(半/全角空格)的段
  //   不再叠加, 避免与自带缩进的中文 TXT 双重缩进。仅 TXT 阅读器生效。
  uint8_t paraIndentChars = 4;
  uint8_t paragraphAlignment = JUSTIFIED;
  // [2026-11-23 用户指令"深色做成记忆开关"] 阅读深色模式(黑底白字)开关: 0=关(默认), 1=开。
  //   与自动翻页同套路 —— 不进 SettingsList(不出现在板端设置列表), 经 toJson/fromJson 手动
  //   持久化 NVS; 恢复出厂经 SETTINGS.resetToDefaults() 自动回默认关。作用域仍限阅读会话:
  //   两个阅读器 onEnter 按本开关应用 display.setInverted、onExit 强制恢复白底(见 2026-11-23
  //   迭代 19), 主页/文件浏览器等其它界面永不被反色。旧 JSON 键 globalDarkMode 仍不读不写。
  uint8_t readerDarkMode = 0;
  // 【阅读菜单】自动翻页间隔(秒): 0 = 关, 2..60 = 每隔 N 秒自动翻一页。
  //   由三阅读器菜单的 PageJumpPopup 写入(范围 2-60, 输入 >60 钳到 60, 1 钳到 2, 0/空 = 关)。
  //   JSON key 名保持 "readerAutoTurnOption" 不变, 仅语义由"档位索引"变为"秒数", 旧档位 1-4 自动映射为秒数。
  uint8_t readerAutoTurnOption = 0;
  // Auto-sleep timeout setting (default 10 minutes). Legacy sleepTimeout enum values are migration-only.
  // 31 (=SLEEP_TIMEOUT_NEVER_MINUTES) 表示永不休眠; getSleepTimeoutMs() 在该值时返回 0 即禁用自动休眠。
  uint8_t sleepTimeoutMinutes = 10;  // 默认 10 分钟自动休眠
  // E-ink refresh frequency (default 15 pages)
  uint8_t refreshFrequency = REFRESH_15;
  uint8_t hyphenationEnabled = 0;

  // Reader screen margin settings
  static constexpr uint8_t SCREEN_MARGIN_MIN = 5;
  static constexpr uint8_t SCREEN_MARGIN_MAX = 40;
  static constexpr uint8_t SCREEN_MARGIN_STEP = 5;
  uint8_t screenMargin = SCREEN_MARGIN_MIN;
  // OPDS download destination folder ("" = SD root). Global; edited from the
  // OPDS server list. Persisted via a category-less SettingInfo::String in
  // SettingsList.h, so it stays out of the on-device Settings screen.
  char opdsDownloadFolder[64] = "";
  // On-disk filename format for OPDS downloads (0=Author-Title default, 1=Title-Author,
  // 2=Title). See OpdsFilenameFormat. Persisted via a category-less SettingInfo::Enum,
  // edited from the OPDS server list; hidden from the on-device Settings screen.
  uint8_t opdsFilenameFormat = 0;
  // Hide battery percentage
  uint8_t hideBatteryPercentage = HIDE_NEVER;
  // Long-press page turn button behavior
  uint8_t longPressButtonBehavior = OFF;
  // Long-press Confirm function in EPUB reader (cycles through LONG_PRESS_MENU_FUNCTION values).
  // [2026-10-29] 默认改为 LP_MENU_BOOKMARK: EPUB 与 TXT 对齐 —— 长按 Confirm 即加/移书签(出箱即用),
  //   无需进设置开启; 用户仍可在"设置→长按菜单功能"切回 KOSYNC / DISABLED / 字典。
  uint8_t longPressMenuFunction = LP_MENU_BOOKMARK;
  // UI Theme
  uint8_t uiTheme = LYRA;
  // Sunlight fading compensation
  uint8_t fadingFix = 0;
  // Power button return from footnotes (1 = enabled, 0 = disabled)
  uint8_t pwrBtnFootnoteBack = 1;
  // [2026-11-07] 原 embeddedStyle(书籍 CSS 样式开关)已随 EPUB 书籍 CSS 样式布局整体移除。
  // Focus Reading - emphasizes the first part of words with bold
  uint8_t focusReadingEnabled = 0;
  // SD card font family name (empty = use built-in fontFamily)
  char sdFontFamilyName[32] = "";
  // [2026-11-23 路径直达] 当前激活 SD 字体文件的绝对路径(.font bundle 或 .cpfont)。
  //   非空 = 文件浏览器点击"原地激活": 字体文件留在 SD 任意目录, 不拷贝进 /fonts/;
  //   开机 discover() 后按此路径向注册表注入虚拟家族条目, 加载/UI 回退走现有链路。
  //   文件被删除/移动时开机注入自动跳过, ensureLoaded 走"家族消失→清设置"自愈。
  char sdFontFamilyPath[160] = "";

  // [2026-11-26 本书样式] 阅读会话级整套排版覆盖(RAM-only, 【不】落盘 NVS —— saveToFile
  //   手动按键序列化, 本结构不进序列化, NVS 始终只存全局)。落盘载体 = 本书缓存目录
  //   bookstyle.bin(按书完整路径哈希派生的独立目录, 同文件夹多书不冲突), 进书由
  //   EpubReaderActivity::onEnter 读入 / onExit 清除。
  //   active=true 时: 字体/字号/布局(行距/对齐/页边距)/样式(词间距/字间距/段落缩进/段间距/
  //   专注阅读/断字)整套生效本书值 —— 生效值统一走下方 eff* 取数; 面板修改写回本书记录;
  //   本书字体加载失败降级链在 ensureLoaded 内(本书→全局→内置, 绝不清全局设置)。
  struct BookStyleOverride {
    bool active = false;
    char family[32] = "";              // 字体家族名(空 = 跟随全局字体)
    char path[160] = "";               // 字体文件 SD 绝对路径(.font/.cpfont)
    uint8_t fontPointSize = 14;
    uint8_t lineSpacingPct = 0;
    uint8_t paragraphAlignment = 0;    // JUSTIFIED
    uint8_t screenMargin = 20;
    uint8_t wordSpacingPct = 50;
    uint8_t letterSpacingPx = 0;
    uint8_t paraIndentChars = 4;
    uint8_t extraParagraphSpacing = 1;
    uint8_t focusReadingEnabled = 0;
    uint8_t hyphenationEnabled = 0;
  };
  BookStyleOverride bookStyle;

  // ---- 生效值取数(阅读排版单一口径): 本书覆盖激活 → 本书值, 否则 → 全局 ----
  uint8_t effFontPointSize() const { return bookStyle.active ? bookStyle.fontPointSize : fontPointSize; }
  // [2026-11-26 修复"改字号没反应"·真机日志取证] 字体家族口径必须区分两态:
  //   ① 本书已选字体(family 非空) → 用本书字体;
  //   ② 本书档案已激活但 family 为空 = 【本书跟随全局字体】(懒建档的种子就是这种,
  //      见 BookStylePref::dataFromGlobals 不含字体字段) → 必须回落全局家族。
  //   旧口径只看 bookStyle.active → ②态返回空串 → ensureLoaded 走"无 SD 家族"分支
  //   (静默 unloadAll 后 return) → 字号/字体改了都不换装(用户实测: 字号选不中)。
  const char* effSdFontFamily() const {
    return (bookStyle.active && bookStyle.family[0] != '\0') ? bookStyle.family : sdFontFamilyName;
  }
  const char* effSdFontPath() const {
    return (bookStyle.active && bookStyle.path[0] != '\0') ? bookStyle.path : sdFontFamilyPath;
  }
  uint8_t effLineSpacingPct() const { return bookStyle.active ? bookStyle.lineSpacingPct : lineSpacingPct; }
  uint8_t effParagraphAlignment() const {
    return bookStyle.active ? bookStyle.paragraphAlignment : paragraphAlignment;
  }
  uint8_t effScreenMargin() const { return bookStyle.active ? bookStyle.screenMargin : screenMargin; }
  // [2026-11-26 用户指令"词间距移除掉, 不要生效"] 恒中性 50 → 引擎侧空格宽不缩放。
  //   保留本函数是因为 TXT 索引缓存头 / EPUB Section 头都记这个值(磁盘格式不动)。
  uint8_t effWordSpacingPct() const { return 50; }
  uint8_t effLetterSpacingPx() const { return bookStyle.active ? bookStyle.letterSpacingPx : letterSpacingPx; }
  uint8_t effParaIndentChars() const {
    return bookStyle.active ? bookStyle.paraIndentChars : paraIndentChars;
  }
  uint8_t effExtraParagraphSpacing() const {
    return bookStyle.active ? bookStyle.extraParagraphSpacing : extraParagraphSpacing;
  }
  bool effFocusReading() const {
    return bookStyle.active ? bookStyle.focusReadingEnabled != 0 : focusReadingEnabled != 0;
  }
  bool effHyphenation() const {
    return bookStyle.active ? bookStyle.hyphenationEnabled != 0 : hyphenationEnabled != 0;
  }

  // [2026-11-23 我的字体登记表] 被激活过的字体历史(名字+SD 绝对路径), 供 设置→我的字体
  //   列表页展示与一键切换。登记时机 = 每次字体被激活(文件浏览器原地激活/列表页选择),
  //   upsert 去重 + LRU 置顶, 超过上限挤掉最旧。RAM 代价 8×192B≈1.5KB 静态 DRAM
  //   (用户拍板通过); 随 saveToFile 落盘 NVS, 恢复出厂随之清空。
  static constexpr size_t SD_FONT_HISTORY_MAX = 8;
  struct SdFontHistoryEntry {
    char name[32];   // 家族名(与 sdFontFamilyName 同口径, ≤31 字符)
    char path[160];  // 字体文件 SD 绝对路径(.font bundle 或 <Family>_<size>.cpfont)
  };
  SdFontHistoryEntry sdFontHistory[SD_FONT_HISTORY_MAX] = {};
  size_t sdFontHistoryCount = 0;  // 有效条目数(0..SD_FONT_HISTORY_MAX)
  // Dictionary folder name under /dictionaries (empty = no dictionary)
  char dictionaryName[32] = "";
  // Selected sleep-screen wallpaper image (source path on SD, any format: .bmp/.png/.jpg).
  // The "Set Sleep Image" picker converts the chosen image into /.crosspoint/sleep_wallpaper.bmp
  // (what SleepActivity actually renders); this field only records the *source* path so the
  // picker can default-highlight the currently selected image. Empty = none chosen yet.
  char sleepImagePath[256] = "";
  // Show hidden files/directories (starting with '.') in the file browser (0 = hidden, 1 = show)
  uint8_t showHiddenFiles = 0;
  // Remove a book from the Recent Books list when its End-of-Book screen is reached (0 = off, 1 = on)
  uint8_t removeReadBooksFromRecents = 0;
  // Move epub to /Read/ folder on SD card when finished (0 = disabled, 1 = enabled)
  uint8_t moveFinishedToReadFolder = 0;
  // [2026-09-24 移除] 原 backShortToFileBrowser 设置已删除: 退出阅读器一律"短按 Back → 回文件浏览器(上一级)",
  //   与静默重启 type=7/8 续开行为一致(用户要求"退出阅读器回到上一级, 不再直接退回 Home"); 长按 Back 仍回 Home 作为逃生通道。
  // Image rendering mode in EPUB reader
  uint8_t imageRendering = IMAGES_DISPLAY;
  // Tilt-based page turning (X3 only — requires QMI8658 IMU)
  uint8_t tiltPageTurn = TILT_OFF;
  // 晃动翻页(e39p1 专用, 基于 MXC6655XA 三轴加速度计的左右线性加速度)。
  //   1 = 开(默认), 0 = 关。仅阅读页通电检测; 菜单项在 EPUB/TXT/PDF 阅读菜单内切换。
  uint8_t shakePageTurn = 1;
  // Touch screen reader zones/gestures on boards with a touch controller.
  uint8_t touchReaderControls = TOUCH_READER_ON;
  // Language setting (Language enum index; 见 lib/I18n/I18nKeys.h Language 枚举)。
  //   默认 EN(0); 国行 env(e39p1_cn) 注入 -DDEFAULT_LANG_CN=1 时改为 ZH(1),
  //   使首次开机 / 恢复出厂设置后无 NVS 语言记录时默认中文; 用户手动改过语言(NVS 已存)不受影响。
  //   开机时 main.cpp 读取本字段恢复语言, SETTINGS.language 取本初值即落到中文。
  //   [2026-11-16] 语言精简为 EN/ZH 后枚举为 EN=0 / ZH=1, 原硬编码 31 已越界。
  //   [2026-12-02] e39p1_jan(日本版) 注入 -DDEFAULT_LANG_JA=1 时改为 JP(2) —— 默认日语,
  //   语义与 DEFAULT_LANG_CN 完全同构(仅影响无 NVS 记录的首次开机/恢复出厂)。
#ifdef DEFAULT_LANG_CN
  uint8_t language = 1;   // Language::ZH — 国行(e39p1_cn)默认中文
#elif defined(DEFAULT_LANG_JA)
  uint8_t language = 2;   // Language::JP — 日本版(e39p1_jan)默认日语
#else
  uint8_t language = 0;   // Language::EN — 默认英文
#endif
  // Quick Resume: keep current content visible with moon icon instead of showing a static sleep screen.
  uint8_t quickResumeSleepScreen = QUICK_RESUME_NEVER;

  // Power-off timer(深度睡眠/断电定时器): minutes of inactivity before full shutdown.
  // 0=POWER_OFF_TIMEOUT_DISABLED(禁用, UI 显示 Never); 1..120 为有效超时分钟数(默认 5 分钟); 见 main.cpp 定时器逻辑。
  // [2026-08-21] 默认值 1 -> 5: 用户拍板"没设置默认就 5 分钟"。仅影响首启/存档无该键的情形, 已存 NVS 值不受影响。
  uint8_t powerOffTimeoutMinutes = 5;
  // [2026-08-21] 启动诊断: 本次 powerOffTimeoutMinutes 是否来自 NVS 持久化(true)还是代码默认值(false)。
  // 由 fromJson() 在存档 JSON 含 "powerOffTimeoutMinutes" 键时置 true; 首启/无存档时为 false。
  bool powerOffTimeoutFromNvs = false;
  // Screen shown when the device is powered off.
  uint8_t powerOffScreen = POWER_OFF_DEFAULT;
  // Show on-screen labels for physical buttons (for devices with a status bar / OSD).
  uint8_t showButtonLabels = 1;
  // [2026-10-26] 阅读进度上传开关(Upload Book Progress): 1=启用(退书按 5 周期节流连网上报 setBookProgress),
  // 0=关闭(默认, 用户拍板): 退书不连网、不阻塞、不弹"正在跳转" toast; NVS 阅读计数/时长缓存照常推进(纯离线),
  // 重新开启后下个提交点(%5==0)恢复上传并把累积时长一并 flush。闸门实现见 ReadProgressReporter.cpp 提交点判定处。
  uint8_t uploadBookProgress = 0;
  // Boot password/PIN: empty = disabled. Obfuscated when saved to SD.
  char bootPassword[16] = "";

  static constexpr uint8_t MIN_SLEEP_TIMEOUT_MINUTES = 1;
  static constexpr uint8_t SLEEP_TIMEOUT_NEVER_MINUTES = 31;
  static constexpr uint8_t MAX_SLEEP_TIMEOUT_MINUTES = SLEEP_TIMEOUT_NEVER_MINUTES;

  static constexpr uint8_t MIN_POWER_OFF_TIMEOUT_MINUTES = 0;
  static constexpr uint8_t MAX_POWER_OFF_TIMEOUT_MINUTES = 120;
  static constexpr uint8_t POWER_OFF_TIMEOUT_DISABLED = 0;

  // Callback to resolve SD card font IDs. Set by SdCardFontSystem::begin().
  // Returns font ID or 0 if not found.
  using SdFontIdResolver = int (*)(void* ctx, const char* familyName, uint8_t fontSize);
  SdFontIdResolver sdFontIdResolver = nullptr;
  void* sdFontResolverCtx = nullptr;

  uint16_t getPowerButtonDuration() const {
    return (shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP) ? 10 : 400;
  }
  int getReaderFontId() const;
  // [2026-11-25 阅读菜单"文字设置"] 按任意字号解析正文字体 ID(预览区用暂存字号调用,
  //   逻辑与 getReaderFontId 完全同源: SD resolver 优先, 内置字号就近吸附)。零状态零分配。
  int getReaderFontIdForSize(uint8_t pt) const;

  // Drop the SD font selection and fall back to the built-in family. The reader
  // point size comes back into BUILTIN_READER_POINT_SIZES with it, since that is
  // the only set a built-in family ships — otherwise the settings UI would keep
  // offering a size nothing renders at. Both fields are persisted in one write.
  void clearSdFontFamily();

  // [2026-11-23 我的字体登记表] 登记一条激活记录: 同名条目 → 更新路径并置顶(LRU);
  //   新条目 → 插入队首, 超过 SD_FONT_HISTORY_MAX 挤掉最旧。不落盘 —— 调用方负责
  //   随后调 saveToFile()(与其它设置写入同一惯例, 避免一个动作多次写 NVS)。
  void recordSdFontHistory(const char* name, const char* path);

  // Resolved status-bar composition. Consumers read the spec; only settings
  // editors read the raw fields.
  //
  // Deliberately NOT built under storeMutex: every field it reads is a single
  // byte, so a concurrent settings write can never produce a corrupt value —
  // only a snapshot mixing pre- and post-change fields. That costs at most one
  // e-ink frame drawn with a mixed status bar, which self-corrects on the next
  // refresh. Locking here would instead put a mutex on the render path and
  // stall it behind the SD write inside saveToFile(). Don't add one back.
  struct StatusBarSpec {
    bool showChapterPageCount = false;
    bool showBookProgressPercent = false;
    uint8_t titleMode = HIDE_TITLE;  // STATUS_BAR_TITLE
    bool showBattery = false;
    bool showBatteryPercent = false;
    uint8_t clockMode = STATUS_BAR_CLOCK_HIDE;  // STATUS_BAR_CLOCK_MODE
    bool clock12h = false;
    uint8_t clockUtcOffsetQ = 48;             // 48 = UTC+0
    uint8_t progressBarMode = HIDE_PROGRESS;  // STATUS_BAR_PROGRESS_BAR
    uint8_t progressBarHeightPx = 0;          // (thickness+1)*2; 0 when the bar is hidden
    uint8_t xtcMode = XTC_STATUS_BAR_HIDE;    // XTC_STATUS_BAR_MODE

    bool showsProgressBar() const { return progressBarMode != HIDE_PROGRESS; }
    bool showsTitle() const { return titleMode != HIDE_TITLE; }
    bool showsClock() const { return clockMode != STATUS_BAR_CLOCK_HIDE; }
    // Visibility of the text lane. Clock hardware presence is the caller's
    // concern: pass halClock.isAvailable(), or true for layout reservation.
    bool textLaneVisible(bool clockAvailable) const {
      return showChapterPageCount || showBookProgressPercent || showsTitle() || showBattery ||
             (showsClock() && clockAvailable);
    }
  };
  StatusBarSpec statusBarSpec() const;

  // Resolved text-rendering configuration for the Epub layout engine. The
  // viewport is renderer/orientation-derived, so the caller supplies it —
  // passing it in keeps a spec from ever existing in a half-filled state.
  // Unlocked for the same reason as statusBarSpec(); see the note above.
  ReaderRenderSpec readerRenderSpec(uint16_t viewportWidth, uint16_t viewportHeight) const;

  static const char* getFilePath() { return "/.aireader/settings.json"; }

  // 【2026-08-14】设置持久化改存 NVS(内部 flash, 与 SD 卡无关): 设置体积小、断电图省心。
  // 【2026-08-22】去掉 SD 兜底: 以 NVS 为唯一权威源, 不再从上方 settings.json 迁移(见 PersistableStore)。
  //   NVS 为空时直接采用代码默认值; 旧的 settings.json 不会被读取, 仅历史残留, 可手动删除。
  static constexpr bool kPersistToNvs = true;
  static const char* getNvsNamespace() { return "crosspoint"; }  // 与 WifiCredentialStore 同命名空间, 键不同不冲突
  static const char* getNvsKey() { return "settings"; }
  void toJson(JsonDocument& doc) const;
  bool fromJson(JsonVariantConst doc);

  // 【作用】把设置整体重置为代码默认值 —— 内存单例 + NVS 一起回默认。清除缓存功能调用。
  //   为什么不能只靠 loadFromFile()：NvsStore::clearAll() 只清 crosspt 命名空间(够不着
  //   crosspoint/settings 键)；即便键被删, loadFromFile() 读不到键也是【直接 return false、
  //   保留内存旧值】(PersistableStore.h:145-147, 该语义只对"冷启动"成立) —— 单例是常驻内存的,
  //   必须显式重置。
  //   实现：栈上构造一个默认实例(私有 ctor 在类作用域内可访问, 成员默认值全靠初始化器),
  //   经 toJson→fromJson 把默认值灌回本单例 —— 复用现有序列化, 不维护第二份"默认值清单"。
  // 【入参】无。【返回值】true=内存与 NVS 均已回默认; false=NVS 写回失败(内存仍已是默认值)。
  bool resetToDefaults() {
    CrossPointSettings def;  // 私有 ctor: 类作用域内可访问; 所有成员由默认初始化器给值
    JsonDocument doc;
    def.toJson(doc);
    if (!fromJson(doc.as<JsonVariantConst>())) return false;
    return saveToFile();  // 默认值写回 NVS, 下次冷启动读到的也是默认
  }

  static void validateFrontButtonMapping(CrossPointSettings& settings);
  static uint8_t sleepTimeoutEnumToMinutes(uint8_t legacyValue);

  float getReaderLineCompression() const;
  // [2026-11-26 行距改倍数制] 档位 → 行高倍数统一映射(面板预览/设置页预览/引擎共用同一公式):
  //   倍数 = {1.0, 1.1, 1.2, 1.3, 1.45, 1.6, 1.75}(默认档 0 = 1.0 = 字体自然行高)。
  //   level 越界按默认档处理。
  static float lineCompressionForLevel(uint8_t level);
  // [2026-11-26 行距改倍数制·升级迁移] 旧"额外间距百分比"档位索引 → 新"倍数"档位索引。
  //   旧表压缩系数 = (100+pct)/120 → {0.833, 0.917, 1.0, 1.083, 1.208, 1.333, 1.458};
  //   新表倍数 = {1.0, 1.1, 1.2, 1.3, 1.45, 1.6, 1.75}。按系数就近映射:
  //   旧 0/1/2(比 1.0 更紧, 新表无更紧档)→ 新 0(1.0); 旧 3→1; 旧 4→2; 旧 5→3; 旧 6→4。
  //   越界值(如旧默认哨兵 20)→ 新默认档 0。
  static uint8_t migrateLineSpacingLevel(uint8_t oldLevel);
  unsigned long getSleepTimeoutMs() const;
  int getRefreshFrequency() const;
};

// Helper macro to access settings
#define SETTINGS CrossPointSettings::getInstance()
