#pragma once

// ===========================================================================
// OtherTransferActivity.h — "Other Transfer Methods" 传书指南页
// ---------------------------------------------------------------------------
// 【文件作用】
//   从 SyncAppActivity 的 "Other Transfer Methods" 行进入的二级页(用户 2026-08-24 要求)。
//   整合两种传书方式的操作步骤, 按 2026-09-14 截图渲染: Header 标题由 AP 状态决定(已启动热点/热点已关闭),
//   中部 10pt 居中列出 Wi-Fi 传书 + TF 卡传书两套步骤, 底部 Back/Confirm 按钮。
//   步骤 3 的浏览器地址运行时从 WiFi.softAPIP() 取真实 IP(默认 192.168.4.1; 本工程未调
//   softAPConfig()), IP 独占一行并以 ':' 开头; mDNS 兜底保留空位(项目 AP_HOSTNAME="ai-reader", 原值 "crosspoint")。
//
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <string>            → std::string(状态文案 / 步骤文案的存放)。
//   <vector>            → std::vector<std::string>(多行文本逐行布局)。
//   "activities/Activity.h" → Activity 基类: onEnter/onExit/loop/render(RenderLock&&) 等虚函数;
//                              renderer / mappedInput 引用; requestUpdate()/finish(); startActivityForResult。
//   <WiFi.h>            → WiFi.getMode() / WiFi.softAPIP() / WiFi.SSID() / WiFi.status(),
//                          wl_status_t(WL_CONNECTED 等枚举), IPAddress 包装。
// ===========================================================================

#include <string>
#include <vector>

#include "activities/Activity.h"
#include <WiFi.h>

// 【作用】传书指南页: 顶部 AP 状态行 + 中部 Wi-Fi/TF 卡两步步骤 + 底部 Back/Confirm 按钮。
//   状态机简单(只需区分 AP 是否已启动, 控制 Confirm 按钮文案), 不涉及后台 worker, 不持锁。
class OtherTransferActivity final : public Activity {
 public:
  // 【作用】构造 OtherTransferActivity, 只透传 name/renderer/mappedInput 给基类;
  //   真实渲染在 onEnter() / render() 第一次拉起。
  // 【入参】renderer    —— 墨水屏渲染器引用;
  //         mappedInput —— 输入映射管理器引用(Back / Confirm 处理)。
  // 【返回值】无。
  explicit OtherTransferActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("OtherTransfer", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  // AP 模式状态(运行时查 WiFi.getMode() 也行, 这里缓存仅用于避免每秒抖动, 实际以 WiFi.getMode() 为准)。
  // 留空备用, render 直接调 WiFi 即可, 不需要字段。

  // ── 渲染辅助 ────────────────────────────────────────────────────────────────
  // 【作用】按词换行(超长单词硬断), 适配 maxW 居中显示。本地副本(与 SystemUpdateActivity 同步算法,
  //         不抽公共 base class 以保持两个 Activity 独立)。
  // 【入参】text —— 原文; maxW —— 最大像素宽; fontId —— 字体 id(决定字符宽)。
  // 【返回值】std::vector<std::string> —— 逐行文本(已按词断好)。
  std::vector<std::string> wrapText(const std::string& text, int maxW, int fontId) const;
};
