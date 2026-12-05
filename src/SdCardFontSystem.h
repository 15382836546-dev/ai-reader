#pragma once

#include <SdCardFontManager.h>
#include <SdCardFontRegistry.h>

#include "uiTypography.h"  // [2026-11-26] kUiOnlyPointSize: 界面唯一字号档(默认参数用)

#include <atomic>

class GfxRenderer;

/// Facade that owns the SD card font registry, manager, and resolver logic.
/// Hides implementation details behind a single begin() + ensureLoaded() API.
class SdCardFontSystem {
 public:
  SdCardFontSystem() = default;
  SdCardFontSystem(const SdCardFontSystem&) = delete;
  SdCardFontSystem& operator=(const SdCardFontSystem&) = delete;
  /// Discover SD card fonts and load user's saved selection. Call once during setup.
  void begin(GfxRenderer& renderer);

  /// [UI-only 精简加载·2026-11-24] 给"页面【不吃 SD 功能】、只画 UI 文案"的路径用:
  ///   传书(手机/电脑/热点)、扫码绑定、配网、设置页。
  ///   与 begin() 的差别(这三点就是 26KB 与 8KB 的全部差距):
  ///     ① 只装【UI 需要的那个尺寸】(默认 14pt)一个实例 —— begin() 装 reader 尺寸实例,
  ///        随后 setupUiFallbacks 再装 14pt/16pt, 三个实例 ≈26KB(实测; 2026-11-26 起
  ///        16pt 槽已从 UI 侧退役, 全量路径为 reader 尺寸 + 14pt 两个实例);
  ///     ② 【不】补读 APP_STATE / RECENT_BOOKS / KOREADER / OPDS 四个 SD store
  ///        (那是 ensureSdReadyForReopen 的副作用, 这些页面一个都不需要);
  ///     ③ 【不】改 SETTINGS / 【不】写 NVS(与 begin() 的"自动选家族并落盘"行为不同:
  ///        静默重启路径不该写 NVS, 否则一次进页就多一次 NVS 擦写)。
  ///   堆开销 ≈8KB(单个实例: advance 表 6144B + 区间表 504B + kern 类表 ≈2.3KB)。
  ///   要求: 调用前 SD 必须已挂载(要读 .cpfont); 家族必须【精确】有该尺寸的文件。
  ///   失败一律返回 false(软失败): 调用方回落到开机 flash 烘焙 CJK, 功能无损。
  bool beginUiOnly(GfxRenderer& renderer, uint8_t uiPointSize = kUiOnlyPointSize);

  /// [UI-only 收敛·2026-11-24] 页面只画 UI 文案时, 把内存里的 SD 字体【收敛】到"只留 UI
  ///   需要的那个尺寸"一个实例。
  ///   为什么需要: 传书页有两条到达路径 ——
  ///     ① 静默重启直达: main.cpp 的 catch-up 已按 beginUiOnly 装好单实例(≈8KB), 本函数
  ///        看到已是单实例 → 什么都不做;
  ///     ② 首页/设置正常进入: SD 字体早被 HomeActivity 用 begin() 装成 reader+14+16 三个
  ///        实例(≈26KB) —— 对"不显示正文"的传书页是纯白载, 且渲染时持续走 SdCardFont 的
  ///        glyph 读取路径(mini arena 分配)会把 largest 切碎(实测 30.9KB→6.9KB)。
  ///        本函数把它 unload 后重装成单实例 → 与路径①完全一致。
  ///   【前置条件】调用方必须持有 RenderLock(unloadAll 会 delete 字体对象)。
  ///   【返回值】true = 内存里现在是"恰好一个 UI 尺寸实例"; false = 无 SD / 加载失败
  ///             (调用方回落 flash 烘焙 CJK, 功能无损)。
  bool convergeToUiOnly(GfxRenderer& renderer, uint8_t uiPointSize = kUiOnlyPointSize);

  /// [UI-only 粘滞模式·2026-11-24] 打开后, ensureLoaded() 走 UI-only 精简路径(只装 14pt
  ///   单实例)而不是全量路径(reader 尺寸 + 14pt, ≈18KB)。
  ///   为什么需要: 传书页收敛到单实例后, 若页面渲染到 flash 烘焙字(778 字)盖不住的中文
  ///   (最常见 = 中文 Wi-Fi SSID), resolveTextFontId 会触发惰性重载钩子 → ensureLoaded()
  ///   → 全量重载 → 26KB 全部回来, 精简就白做了。
  ///   传书页 onEnter 置 true, onExit 置 false —— 退出后首页/阅读器下次需要时自动恢复全量。
  void setUiOnlyMode(bool on) { uiOnlyMode_.store(on, std::memory_order_release); }
  bool uiOnlyMode() const { return uiOnlyMode_.load(std::memory_order_acquire); }

  /// [重载抑制·2026-11-24 用户拍板] 传书页(手机/电脑/热点)【不加载 SD 字库】—— 页面中文
  ///   全部走开机 flash 烘焙的简体字库(NOTOSANSSC_UI_14, ~778 个 UI 文案用字), 零额外占用。
  ///   suppressForUiOnlyPage(): 卸载已加载的 SD 字体(回收 ≈26KB/15KB, largest 回弹)并打开
  ///   抑制开关; releaseForUiOnlyPage(): 关闭抑制。onExit 后首页/阅读器需要时由 CJK miss
  ///   钩子自动全量重载。
  ///   【为什么必须抑制】卸载后 fallback 表为空, 页面若渲染到 flash 盖不住的中文
  ///   (典型 = 中文 Wi-Fi SSID 生僻字), resolveTextFontId 会触发惰性重载钩子 →
  ///   ensureLoaded() → 全量重载 → 占用全部回来, 抑制就白做了。
  ///   【代价】传书页期间, 超出 778 字的动态中文(中文 SSID 生僻字)显示为豆腐 ——
  ///   1.3.0 亦如此, 非回归。固定 UI 文案不受影响(候选①' flash 烘焙字整串全覆盖)。
  ///   【持锁】suppressForUiOnlyPage 内部走 unloadForIdle(会 delete 字体对象) → 调用方
  ///   必须持有 RenderLock。releaseForUiOnlyPage 只写原子标志, 无锁要求。
  void suppressForUiOnlyPage(GfxRenderer& renderer);
  void releaseForUiOnlyPage() { reloadSuppressed_.store(false, std::memory_order_release); }
  bool reloadSuppressed() const { return reloadSuppressed_.load(std::memory_order_acquire); }

  /// [2026-11-26 用户指令"阅读器里的所有界面都用文字设置里选的字体"] 阅读菜单/书签/章节/
  ///   脚注等【阅读器内部界面】不再临时换装全局字体 —— 整个阅读会话保持"文字设置"里选的
  ///   那本书的字体(正文 + 菜单 + 弹框一致)。换装机制整体删除(原 swapToGlobalForMenu/
  ///   restoreReaderFontAfterMenu/clearMenuFontSwap + ensureLoaded 里的换装态闸门)。
  ///   为什么删而不是留: ①换装= 卸载本书实例 + 装全局 14pt 单实例, 每次进出菜单各一轮
  ///   卸载/装载(≈150ms SD 读 + 墓碑 churn); ②换装期间 UI 的 CJK 回退指向全局家族, 与
  ///   正文不同族, 同一屏里字形粗细/风格不一致; ③不换装不增加常驻内存 —— 阅读会话本来就
  ///   同时驻留"本书正文字号实例 + 同家族 14pt UI 回退实例"(setupUiFallbacks), 换装只是把
  ///   前者换成全局家族的同名产物, 峰值实例数不变。
  ///   注: TXT 阅读器本来就一直是本书字体(无换装), 删除后 EPUB 与 TXT 行为一致。

  /// Ensure the correct SD font family is loaded for the current settings.
  /// Call before entering the reader or after settings change.
  /// Also re-discovers if the registry has been marked dirty (e.g. by web upload).
  void ensureLoaded(GfxRenderer& renderer);

  /// [2026-11-26 用户指令"当前阅读器字体和界面字体一致时不用卸载"] keepUiInstanceIfSame:
  ///   true = 调用方确认"本次会话用的就是全局字体(没用本书专属字体)", 此时若当前驻留的
  ///   实例恰好就是 home 需要的【全局家族 + 14pt + 单实例】, 则【保留不卸】—— home 直接
  ///   复用同一份实例, 省掉一次卸载+一次 SD 读(≈150ms)与一轮墓碑 churn(碎片风险)。
  ///   条件不满足(本书专属字体 / 16pt 读字号 / 多实例)照旧全量卸载。
  ///   false = 一律全量卸载(原行为)。
  ///
  /// [2026-11-11 空闲全卸载] Unload every loaded SD font instance entirely and
  /// physically reclaim the deferred-free tombstone ring. Call on reader exit
  /// (must hold the RenderLock, same context as releaseSdCardFontCaches(true)):
  /// frees glyph caches, advance tables, codepoint interval tables, kern/lig
  /// class tables and the .cpfont file handle — the heap returns to its
  /// pre-book baseline instead of keeping ~10-20KB of font metadata resident.
  /// The registry stays intact (fontsDiscovered_ unchanged); the next reader
  /// entry reloads via ReaderActivity::onEnter's ensureLoaded(), and dynamic
  /// CJK UI text (book/file names) reloads lazily via the GfxRenderer CJK
  /// fallback miss hook. Fixed Chinese UI strings are unaffected (they render
  /// from the flash-baked CJK font, resolveTextFontId candidate ①).
  /// No-op when no SD family is loaded (preserves the boot-time flash fallback).
  void unloadForIdle(GfxRenderer& renderer, bool keepUiInstanceIfSame = false);

  /// Resolve an SD card font ID from family name + reader point size.
  /// Returns 0 if not found. Used by CrossPointSettings::getReaderFontId().
  int resolveFontId(const char* familyName, uint8_t pointSize) const;

  /// [2026-11-30 状态栏章节标题固定 14pt] 返回【已驻留】的 14pt(= kUiOnlyPointSize 界面
  ///   唯一字号档) SD 实例 ID; 没有驻留实例时返回 0(调用方回退旧解析逻辑)。
  ///   【零新增内存】纯查表绝不新装: 阅读会话内 setupUiFallbacks 必然为 UI_12 档登记
  ///   钳制到 14pt 的 SD 回退实例(12pt 钳到 kMinCjkPointSize=14; reader 字号恰为 14 时
  ///   loadFamilyExtraSize 去重直接复用正文全量实例) → 标题直接复用这份常驻实例,
  ///   advance 表/字形缓存都是现成的, 不花一个字节。
  ///   【家族口径】manager 同一时刻只驻留一个家族(本书覆盖优先), 天然"标题跟当前
  ///   阅读会话的字体家族走"。
  ///   【查不到的情形】无 SD 家族 / 家族无 CJK 覆盖(setupUiFallbacks 跳过) / 家族没有
  ///   14pt 文件 —— 三种情形调用方回退"跟正文字号解析"的旧行为。
  int statusBarTitleFontId() const {
    return manager_.getLoadedFontIdAtSize(kUiOnlyPointSize);
  }

  /// Access the registry (e.g. for settings UI to enumerate available fonts).
  const SdCardFontRegistry& registry() const { return registry_; }

  /// Non-const access to the registry (for FontInstaller).
  SdCardFontRegistry& registry() { return registry_; }

  /// Mark the registry as needing re-discovery.
  /// Thread-safe: can be called from the web server task.
  void markRegistryDirty() { registryDirty_.store(true, std::memory_order_release); }

  /// [2026-11-11] Whether fonts have actually been discovered from a mounted SD card.
  /// false means begin() only ran the resolver-registration part (SD gate skipped the
  /// scan because the card was not mounted yet) — caller (HomeActivity) can use this
  /// to re-run begin() as a catch-up after on-demand mounts from other paths.
  bool fontsDiscovered() const { return fontsDiscovered_; }

  /// [2026-11-25 回首页回装] "配置了 SD 字族但当前零实例" = 退出阅读器被 unloadForIdle
  ///   全卸载后尚未回装的状态(实测: 英文书回首页, 屏上无 CJK 动态串 → CJK miss 钩子
  ///   不触发 → UI 字体一直降级 flash 内置字)。
  ///   HomeActivity 轮询据此调 beginUiOnly() 补装【单实例】; 未配置字族恒 false。
  ///   已加载(loadedCount>0)时恒 false, 闸门关死, 重复轮询零成本。
  bool needsHomeReload() const;

  /// [2026-11-26 阅读字号按需装卸·真机返工] home/UI 场景的字库装载口径:
  ///   【只装 14pt 一个实例】(beginUiOnly 同款轻量 advance 缓存), 阅读字号主实例与
  ///   16pt 实例都不装 —— home 不显示正文, 这两个实例是纯白载。
  ///   真机实测(DRAM 300.6KB): 三实例 12+14+16 → largest 59.9KB / 两实例 → 67.9KB /
  ///   单实例(14pt) → ≈78KB。
  ///   【为什么不用"先装全量再卸掉"】实测该做法失败: 卸载走墓碑机制(2s 宽限)+ 反复
  ///   卸装与渲染任务交织 → 堆碎片化(largest 59.9→30.9KB)、loop 卡顿 1.5s。故改为
  ///   "从一开始就不装": 无卸载、无重复装载、无碎片。
  ///   进书时由阅读器 onEnter 的 ensureLoaded() 按生效字号全量升级(读尺寸实例+兜底)。

  /// If the registry is dirty, re-scan the SD card now and clear the flag.
  /// Used by the web UI so uploaded/deleted fonts appear in the list
  /// without waiting for the reader activity to run ensureLoaded().
  void refreshIfDirty() {
    if (registryDirty_.exchange(false, std::memory_order_acquire)) {
      registry_.discover();
    }
  }

 private:
  // Load the active SD family at the built-in UI point sizes and register each
  // as a size-matched CJK fallback for the corresponding UI font, so CJK book
  // titles/list rows render at the same size as the surrounding Latin UI text.
  // No-op when no SD family is loaded. Safe to call repeatedly (sizes already
  // loaded are reused).
  void setupUiFallbacks(GfxRenderer& renderer);

  /// [2026-11-26 阅读字号按需装卸] 装【单个】UI 尺寸实例 + 只登记"钳后字号 == 该尺寸"的
  ///   UI 档位 fallback。home/开机路径与传书页共用(beginUiOnly 同款实现)。
  ///   【入参】pointSize —— 要装的物理尺寸(home = 界面唯一字号档 kUiOnlyPointSize = 14)。
  ///   【内存】单实例 ≈6-8KB(轻量 advance 缓存 192 条), 远小于"读尺寸+14+16"三实例(≈26KB)。
  bool loadUiOnlyInstance(GfxRenderer& renderer, const SdCardFontFamilyInfo& family, uint8_t pointSize);

  SdCardFontRegistry registry_;
  SdCardFontManager manager_;
  std::atomic<bool> registryDirty_{false};
  bool fontsDiscovered_ = false;  // [2026-11-11] true = 已在挂载的 SD 上完成 discover(区分"begin 过但被 SD 闸门跳过")
  // [2026-11-24] true = ensureLoaded() 走 UI-only 精简路径(单实例)。
  //   跨线程读写: 写方 = Activity onEnter/onExit(loopTask), 读方 = ensureLoaded()
  //   (渲染线程经 CJK miss 钩子调用) → 用 atomic 避免数据竞争。
  std::atomic<bool> uiOnlyMode_{false};
  // [重载抑制·2026-11-24 用户拍板] true = ensureLoaded() 直接 no-op(传书页期间禁止任何
  //   SD 字体重载)。写方 = 传书页 onEnter/onExit, 读方 = ensureLoaded(渲染线程) → atomic。
  std::atomic<bool> reloadSuppressed_{false};
  // [2026-11-26 用户指令"阅读器里的所有界面都用文字设置里选的字体"] 原 menuFontSwapped_
  //   (菜单临时换装全局字体的状态位)已随换装机制整体删除 —— 阅读会话全程保持本书字体。
};

// Global SD card font system instance (defined in main.cpp).
extern SdCardFontSystem sdFontSystem;
