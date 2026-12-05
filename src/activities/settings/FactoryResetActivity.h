#pragma once

#include <functional>

#include "activities/Activity.h"

// FactoryResetActivity —— "恢复出厂设置"执行页(设置列表 Action 项跳入)。
// 进入即执行(二次确认已由设置页 OptionPopup 完成, 见 SettingsActivity::case FactoryReset):
//   ① 全量删除 /.aireader/(图书索引缓存 epub_*/txt_*/xtc_*/pdf_* + recent.json + state.json +
//      bookmarks/ + settings.json/wifi.json/opds.json/cloud_dl_state.json + 壁纸文件等);
//      ⚠️ 用户书籍文件在 /Cloud/Book/(及 SD 卡其它自选目录), 不在 /.aireader/, 不受影响。
//   ② OPDS 服务器列表清空;
//   ③ NVS 全清: crosspt 命名空间 prefs_.clear()(含 rc_*/rt_* 图书阅读计数)+ Wi-Fi 凭据;
//   ④ CrossPointSettings 整体回默认值(内存 + "crosspoint"/"settings" 键)。
// 全部完成后 esp_restart() 自动重启 —— 不设返回路径(重启后从开机流程重新走)。
class FactoryResetActivity final : public Activity {
 public:
  explicit FactoryResetActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("FactoryReset", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  bool skipLoopDelay() override { return true; }  // Prevent power-saving mode
  void render(RenderLock&&) override;

 private:
  enum State { RESETTING, FAILED };

  State state = RESETTING;

  int clearedCount = 0;
  int failedCount = 0;
  // [2026-11-16 SD 挂载兜底] FAILED 态的原因区分: true = "SD 卡未挂载/补挂失败, SD 数据
  //   未删除"(失败页第二行画 tr(STR_INSERT_SD) 提示插卡); false = 其它失败(画原
  //   tr(STR_CHECK_SERIAL_OUTPUT) 提示查串口)。只在 doFactoryReset 的 SD 兜底分支置 true。
  bool failedNoSd_ = false;
  void beginReset();
  void doFactoryReset();
};
