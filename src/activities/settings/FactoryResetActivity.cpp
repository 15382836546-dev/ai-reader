#include "FactoryResetActivity.h"

#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <esp_system.h>  // esp_restart(): 恢复出厂完成后软重启, 从开机流程以全默认状态启动

#include "MappedInputManager.h"
#include "NvsStore.h"  // NvsStore::instance().clearAllForFactoryReset() —— 恢复出厂专用 NVS 全清(crosspt 命名空间 prefs_.clear(), 含 rc_*/rt_* 图书阅读计数), 并连带清 Wi-Fi 凭据(crosspoint 命名空间)
#include "CrossPointSettings.h"  // SETTINGS.resetToDefaults() —— 设置(内存+NVS "crosspoint"/"settings" 键)整体回默认值
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookCacheUtils.h"  // clearAllReaderCache() —— 全量删除 /.aireader/ 全部内容(索引缓存+recent.json+state.json+bookmarks/+各配置文件)并重建空根目录
#include "util/TaskWatchdog.h"    // resetTaskWatchdogIfSubscribed() —— 全量删除 SD I/O 可能超 5s, 经 progressCb 周期喂 TWDT

#include "OpdsServerStore.h"  // OPDS_STORE.clear() —— 清空 OPDS 服务器列表("crosspoint"/"opds" 键, NvsStore 够不着)

void FactoryResetActivity::onEnter() {
  Activity::onEnter();

  // 二次确认已由设置页 OptionPopup 完成(SettingsActivity::case FactoryReset, 与 ClearCache 同款)。
  // 进入即 RESETTING(渲染"恢复出厂中"), 实际删除推迟到 loop() 首拍执行(与 ClearCacheActivity 同款,
  // 避免 onEnter 内 requestUpdateAndWait 的时序风险)。
  state = RESETTING;
  requestUpdate();
}

void FactoryResetActivity::onExit() { Activity::onExit(); }

void FactoryResetActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  renderer.clearScreen();

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_FACTORY_RESET));

  if (state == RESETTING) {
    renderer.drawCenteredText(UI_12_FONT_ID, pageHeight / 2, tr(STR_FACTORY_RESETTING));
    renderer.displayBuffer();
    return;
  }

  if (state == FAILED) {
    // [2026-11-16] 失败原因分文案: 无卡(补挂失败) → 第二行提示插 SD 卡;
    //   其它失败(NVS 未初始化等极端情况) → 保持原"查串口"提示。
    renderer.drawCenteredText(UI_12_FONT_ID, pageHeight / 2 - 20, tr(STR_FACTORY_RESET_FAILED), true,
                              EpdFontFamily::BOLD);
    renderer.drawCenteredText(UI_12_FONT_ID, pageHeight / 2 + 10,
                              failedNoSd_ ? tr(STR_INSERT_SD) : tr(STR_CHECK_SERIAL_OUTPUT));

    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer();
    return;
  }
}

void FactoryResetActivity::beginReset() {
  LOG_DBG("FACTORY", "Starting factory reset");
  {
    RenderLock lock(*this);
    state = RESETTING;
  }
  requestUpdateAndWait();  // 先把"恢复出厂中"画面推上面板(删除期间面板不再刷新, e-ink 残留即进度提示)
  doFactoryReset();
}

void FactoryResetActivity::doFactoryReset() {
  LOG_INF("FACTORY", "Factory resetting...");

  // ⓪ [2026-11-16 SD 挂载兜底] 删除主体在 SD 卡(/.aireader)上, 而 clearAllReaderCache 对
  //    "/.aireader 打不开"是静默 return(0,0)(BookCacheUtils.cpp:168, release 构建连 DBG 日志
  //    都没有) —— SD 没挂上时 NVS 侧照清, 表现为"看似恢复成功, 阅读记录原封不动"。入口
  //    requireSdCard() 之后卡仍可能不在(确认到执行之间拔卡/瞬时掉卡), 故删除前强制确认:
  //    作用: HalStorage::ready() -> bool —— 转发 SDCardManager::ready(), 读 begin() 置的
  //          initialized 标志, 不碰硬件。
  //    作用: HalStorage::begin() -> bool —— SDCardManager::begin() 可重复调用(SDMMC 路径
  //          复用已有块设备对象, 重跑上电时序+卷挂载), 失败只打 [SD] 日志不破坏状态。
  //    补挂仍失败 → 不删任何数据、不重启, 置 FAILED(原因=无卡)走失败页, 用户按 Back 返回。
#ifndef E39P1_NO_SD
  if (!Storage.ready() && !Storage.begin()) {
    LOG_ERR("FACTORY", "SD card not mounted; factory reset aborted (SD data untouched)");
    failedNoSd_ = true;
    state = FAILED;
    requestUpdate();  // 作用: 请求重绘, 把失败页(含插卡提示)推上面板
    return;
  }
#endif

  clearedCount = 0;
  failedCount = 0;

  // ① 全量删除 /.aireader/(图书索引缓存 epub_*/txt_*/xtc_*/pdf_* + recent.json + state.json +
  //    bookmarks/ + settings.json/wifi.json/opds.json/cloud_dl_state.json + 壁纸文件等)并重建空根。
  //    ⚠️ 用户书籍在 /Cloud/Book/(及 SD 其它目录), 不受影响(2026-10-26 代码核实: /.aireader 内
  //    皆生成物, 无书文件)。每条目回调喂 TWDT —— 全量删除 SD I/O 可超 5s 看门狗窗口(2026-09-18 先例)。
  clearAllReaderCache(&clearedCount, &failedCount, []() {
    resetTaskWatchdogIfSubscribed();
  });

  // ② 清空 OPDS 服务器列表(内存置空 + 写回 NVS 空列表, "crosspoint"/"opds" 键)。
  if (!OPDS_STORE.clear()) {
    LOG_ERR("FACTORY", "Failed to clear OPDS servers");
    failedCount++;
  }

  // ③ NVS 全清: crosspt 命名空间 prefs_.clear()(9 个固定设置键 + rc_*/rt_* 图书阅读计数/分钟缓存)
  //    + 连带清 Wi-Fi 凭据(crosspoint/wifi + lastConnectedSsid)。与"清除缓存"的逐键保留版不同,
  //    恢复出厂连图书数据键一起清。
  if (!NvsStore::instance().clearAllForFactoryReset()) {
    LOG_ERR("FACTORY", "Failed to clear NVS");
    failedCount++;
  }

  // ④ 设置整体回默认值(内存单例 + "crosspoint"/"settings" 键): 语言/翻页/休眠/进度上传开关等
  //    全部回代码默认。settings.json(如存在)已随 /.aireader 全量删除, 此处兜底 NVS 侧。
  if (!SETTINGS.resetToDefaults()) {
    LOG_ERR("FACTORY", "Failed to reset settings to defaults");
    failedCount++;
  }

  LOG_INF("FACTORY", "Factory reset done: %d removed, %d failed; rebooting", clearedCount, failedCount);

  // ⑤ 恢复出厂语义: 无论个别条目删除是否失败(NVS/设置已清, SD 残留无碍), 完成后一律自动重启 ——
  //    重启后从开机流程以全默认状态启动, 不设返回路径。个别失败仅记录串口日志供排查。
  //    (state 保持 RESETTING, 重启前画面停留在"恢复出厂中"。)
  esp_restart();  // 作用: 软重启; 不返回
}

void FactoryResetActivity::loop() {
  if (state == RESETTING) {
    // 首拍触发实际删除+重启; esp_restart() 不返回, loop 不会走到这里第二次。
    beginReset();
    return;
  }

  if (state == FAILED) {
    // 失败页(理论上仅 NVS 未初始化等极端情况; SD 条目删除失败仍会照常重启):
    // 等用户按 Back 手动返回设置页。
    int x = 0;
    int y = 0;
    if (mappedInput.wasPressed(MappedInputManager::Button::Back) || mappedInput.wasScreenTapped(x, y)) {
      finish();
    }
    return;
  }
}
