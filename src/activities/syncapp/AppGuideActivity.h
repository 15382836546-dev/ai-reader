#pragma once

// ===========================================================================
// AppGuideActivity.h — "App Download / Device Pairing / Bluetooth Setup" 通用二维码指南页
// ---------------------------------------------------------------------------
// 【文件作用】
//   替换 SyncAppActivity 的 "App Download / Pairing / Bluetooth Setup" 单条入口(原跳到
//   VRCodeActivity 那个 BLE+Wi-Fi 配网页); 现按用户 2026-08-24 截图拆成 3 个独立入口, 每条
//   跳到一个参数化的 AppGuideActivity 实例, 内容不同但布局共享:
//     - App Download        : 显示"安装 AI-Reader App"的二维码(载荷 = 下载页 URL)
//     - Device Pairing      : 显示"扫码绑定设备"的二维码(载荷 = 设备序列号)
//     - Bluetooth Setup     : 显示"蓝牙配对"的二维码(载荷 = 设备序列号)
//   整体布局(按截图):
//     ┌─────────────────────────────────────┐
//     │ [drawHeader 标题栏 + 版本 + 分隔线] │  title bar
//     │                                     │
//     │  1. <Step 1 文本>                   │  步骤 1(10pt 居中,带数字编号)
//     │  2. <Step 2 文本 - 新文案>          │  步骤 2(10pt 居中)
//     │                                     │
//     │  ┌────────────┐                     │  QR code(占据剩余中部空间, 居中)
//     │  │   QR code  │                     │
//     │  └────────────┘                     │
//     │                                     │
//     │  « Back                             │  底部 drawButtonHints
//     └─────────────────────────────────────┘
//   全程英文(项目 UI 铁律), 字符串不进 i18n yaml(与本工程"短静态英文用字面量"的惯例一致,
//   也避开 regenerate gen_i18n.py 才能生效的限制)。
//
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <string>            → std::string(标题/步骤/二维码载荷存储)。
//   <vector>            → std::vector<std::string>(多行文本逐行布局)。
//   "activities/Activity.h" → Activity 基类: onEnter/onExit/loop/render(RenderLock&&) 等虚函数;
//                              renderer/mappedInput 引用; requestUpdate()/finish();
//                              startActivityForResult 启动子 Activity。
// ===========================================================================

#include <string>
#include <vector>

#include "activities/Activity.h"

class AppGuideActivity final : public Activity {
 public:
  // 【作用】构造 AppGuideActivity, 仅把 4 个内容字段存为成员; 不进行任何渲染或网络操作。
  // 【入参】renderer    —— 墨水屏渲染器引用;
  //        mappedInput —— 输入映射管理器引用(Back 处理);
  //        headerTitle —— 顶部标题栏文案("App Download" / "Device Pairing" / "Bluetooth Setup");
  //        stepOne     —— 步骤 1 文本;
  //        stepTwo     —— 步骤 2 文本(用户 2026-08-24 指定: In the app, tap '+' to scan the
  //                       device's QR code for binding and network configuration);
  //        qrPayload   —— 二维码载荷(URL / 设备序列号 / 其它字符串)。
  // 【返回值】无。
  AppGuideActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string headerTitle,
                   std::string stepOne, std::string stepTwo, std::string qrPayload);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  // 标题栏 + 步骤文本 + 二维码载荷(全部 hardcoded 英文, 不走 i18n)
  std::string headerTitle_;
  std::string stepOne_;
  std::string stepTwo_;
  std::string qrPayload_;

  // ── 渲染辅助 ─────────────────────────────────────────────────────────────
  // 【作用】按词换行(超长单词硬断), 适配 maxW 居中显示。本地副本(与 OtherTransferActivity /
  //         SystemUpdateActivity 同步算法, 不抽公共 base class 以保持各 Activity 独立)。
  // 【入参】text —— 原文; maxW —— 最大像素宽; fontId —— 字体 id(决定字符宽)。
  // 【返回值】std::vector<std::string> —— 逐行文本(已按词断好)。
  std::vector<std::string> wrapText(const std::string& text, int maxW, int fontId) const;
};
