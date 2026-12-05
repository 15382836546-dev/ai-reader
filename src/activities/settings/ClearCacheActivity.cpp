#include "ClearCacheActivity.h"

#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>

#include "MappedInputManager.h"
#include "NvsStore.h"  // NvsStore::instance().clearAll() —— 逐键清除 NVS(crosspt 固定 key, 保留 rc_*/rt_* 图书数据键), 并连带清 Wi-Fi 凭据(crosspoint 命名空间)
#include "CrossPointSettings.h"  // SETTINGS.resetToDefaults() —— 把用户设置(内存+NVS crosspoint/settings)整体重置为默认值; NvsStore::clearAll() 够不着该键, 必须显式调
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookCacheUtils.h"

#include "OpdsServerStore.h"    // OPDS_STORE.clear() —— 清空 OPDS 服务器列表(state.json/APP_STATE 保留, 不再需要 CrossPointState.h)

void ClearCacheActivity::onEnter() {
  Activity::onEnter();

  // [2026-09-04] 确认已由设置页的 OptionPopup 完成(SettingsActivity::case ClearCache);
  //   本 Activity 进入即进入 CLEARING(渲染"清除中"), 实际清除推迟到 loop() 首拍调用 beginClear(),
  //   与原本"确认后从 loop() 触发清除"的路径一致(避免 onEnter 内 requestUpdateAndWait 可能的时序风险)。
  state = CLEARING;
  requestUpdate();
}

void ClearCacheActivity::onExit() { Activity::onExit(); }

void ClearCacheActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  renderer.clearScreen();

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_CLEAR_READING_CACHE));

  if (state == CLEARING) {
    renderer.drawCenteredText(UI_12_FONT_ID, pageHeight / 2, tr(STR_CLEARING_CACHE));
    renderer.displayBuffer();
    return;
  }

  if (state == FAILED) {
    renderer.drawCenteredText(UI_12_FONT_ID, pageHeight / 2 - 20, tr(STR_CLEAR_CACHE_FAILED), true,
                              EpdFontFamily::BOLD);
    renderer.drawCenteredText(UI_12_FONT_ID, pageHeight / 2 + 10, tr(STR_CHECK_SERIAL_OUTPUT));

    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer();
    return;
  }
}

void ClearCacheActivity::beginClear() {
  LOG_DBG("CLEAR_CACHE", "Starting cache clear");
  {
    RenderLock lock(*this);
    state = CLEARING;
  }
  requestUpdateAndWait();
  clearCache();
}

void ClearCacheActivity::clearCache() {
  LOG_DBG("CLEAR_CACHE", "Clearing cache...");

  clearedCount = 0;
  failedCount = 0;

  // [2026-10-26 用户要求改] 只清 /.aireader 下"用户图书数据"以外的条目(bookmarks/、settings.json、
  //        wifi.json、opds.json、cloud_dl_state.json、壁纸文件等), 【保留】:
  //        ① epub_*/txt_*/xtc_*/pdf_* 书型缓存目录 = 图书索引/分页缓存(下次打开秒开, 不重建);
  //        ② recent.json = 最近阅读列表 + 每本书已读进度百分比(翻页记录);
  //        ③ state.json = 当前打开书记忆(openEpubPath)/睡前界面记忆。
  //        原实现(clearAllReaderCache)是全量恢复出厂, 连索引/进度/最近阅读一起抹 —— 已按需求撤换。
  clearAllReaderCacheKeepUserData(&clearedCount, &failedCount);

  // [2026-10-26 随上条保留] 不再 APP_STATE.reset(): state.json 已保留, 内存单例也保持原样 ——
  //        重置会把 openEpubPath(当前打开书)/睡前界面记忆清零并被 saveToFile 写回, 造成"翻页记录"假删。
  //        原注释: 仅删 state.json 文件不够, APP_STATE 常驻单例会写回旧进度 —— 现在连文件带内存都保留, 无此问题。

  // 【作用】清空 OPDS 服务器列表(内存置空 + 写回 NVS 空列表)。OPDS 与 Wi-Fi/设置同处 "crosspoint"
  //        命名空间但存于 "opds" 键, NvsStore::clearAll() 只清 "wifi" 键够不着, 故独立清除。
  if (!OPDS_STORE.clear()) {
    LOG_ERR("CLEAR_CACHE", "Failed to clear OPDS servers");
    failedCount++;
  }

  // [2026-10-26 随上条保留] 不再 RECENT_BOOKS.clear(): recent.json 保留 = 最近阅读 + 翻页进度百分比
  //        都不动。原注释(清掉后首页"继续阅读"不指向已删缓存)已不适用 —— 书稿缓存本就未删, 指向仍有效。

  // [2026-09-04] 清除 NVS(改 2026-10-26): NvsStore::clearAll() 现在【逐键】清 crosspt 固定 key
  //   (开机密码 / 关机画面 / 壁纸路径 / fbsqr / 按键标签 / 进度上传开关 / 首页选中 / 续开记录),
  //   【保留】rc_<特征码>/rt_<特征码> 图书数据键(阅读次数节流计数 + 待提交分钟缓存);
  //   并【内部连带】调用 WifiCredentialStore::clearAll() 清独立命名空间 crosspoint 的已存 Wi-Fi 凭据
  //   + lastConnectedSsid(用户明确要求"连 WiFi 一起清")。清掉 fbsqr 后下次开机可能再次自动打开 ScanQR 页。
  if (!NvsStore::instance().clearAll()) {
    LOG_ERR("CLEAR_CACHE", "Failed to clear NVS");
    failedCount++;
  }

  // [2026-09-08 用户反馈] 设置项清除后没有回到默认值 —— 根因: NvsStore::clearAll() 只清
  //   "crosspt" 命名空间(+crosspoint/wifi 凭据), 而 CrossPointSettings 持久化在
  //   "crosspoint"/"settings" 键, clearAll() 够不着; 且单例常驻内存, loadFromFile() 读不到键
  //   也只保留旧值。此处显式把设置(内存单例 + NVS)整体重置为代码默认值。
  //   返回后 SettingsActivity 的 resultHandler 再 loadFromFile()+rebuildSettingsLists(),
  //   UI 即显示默认值。
  if (!SETTINGS.resetToDefaults()) {
    LOG_ERR("CLEAR_CACHE", "Failed to reset settings to defaults");
    failedCount++;
  }

  LOG_DBG("CLEAR_CACHE", "Cache cleared: %d removed, %d failed", clearedCount, failedCount);

  state = SUCCESS;
  successAtMs = millis();
  // [2026-09-08 用户要求] 不再渲染 "Cache Cleared / N items removed" 结果页 —— 改为在当前
  //   ("Clearing cache...")常驻画面上直接叠加 toast: GUI.drawPopup 居中画提示框并【自行刷新上屏】
  //   (BaseTheme::drawPopup, 与 FileBrowser"设为关机壁纸"/BmpViewer 的 toast 同款)。
  //   文案用现成的 STR_CACHE_CLEARED("Cache Cleared", 英文); 停留 ~1.5s 后由 loop() 自动
  //   finish() 返回设置页, 返回时 SettingsActivity 的 resultHandler 会重新加载 NVS/最近阅读数据。
  GUI.drawPopup(renderer, tr(STR_CACHE_CLEARED));
}

void ClearCacheActivity::loop() {
  if (state == CLEARING) {
    // [2026-09-04] 首拍触发实际清除(书稿缓存目录 + NVS + 最近阅读), 内部 requestUpdateAndWait 渲染
    //   "清除中"后同步执行 clearCache(), 完成后转入 SUCCESS/FAILED。等价于原"确认后从 loop 触发"。
    beginClear();
    return;
  }

  if (state == SUCCESS || state == FAILED) {
    // [2026-09-08] 成功路径: toast 已在 clearCache() 里画好, 停留 ~1.5s 后自动返回设置页
    //   (期间 Back/点按仍可提前退出)。失败路径: 保留原结果页, 等用户手动 Back。
    if (state == SUCCESS && successAtMs != 0 && millis() - successAtMs >= 1500) {
      goBack();  // finish() → popActivity → 触发 SettingsActivity 的 resultHandler(重新加载数据)
      return;
    }
    int x = 0;
    int y = 0;
    if (mappedInput.wasPressed(MappedInputManager::Button::Back) || mappedInput.wasScreenTapped(x, y)) {
      goBack();
    }
    return;
  }
}
