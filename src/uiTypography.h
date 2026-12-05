#pragma once

#include "fontIds.h"  // 同目录优先: src/fontIds.h(src 与 lib/EpdFont/builtinFonts 两份哈希值一致)

#include <cstdint>

// =====================================================================
//  UI 排版常量 —— [2026-11-26 用户指令"界面字号统一" / "标题字号用同一个保存"]
//  放在这里而不是 fontIds.h: 那个文件由 lib/EpdFont/scripts/build-font-ids.sh
//  整体重生成(只含字体 ID 哈希), 语义常量放进去会被脚本冲掉。
// =====================================================================

/// UI 界面的【唯一字号档】。
///   界面上的所有字号档位都收敛到这一档:
///     · 标题(阅读菜单/系统更新等)   → NOTOSANS_14
///     · 弹窗标题与选项               → NOTOSANS_14
///     · 书库标题/正文提示词         → NOTOSANS_14 / NOTOSERIF_14
///     · 状态栏与按键提示            → UI_12 槽(拉丁数字小字); 其中文的 SD 兜底
///                                     本来就钳到 14pt(见 SdCardFontSystem kMinCjkPointSize)
///   意义: 界面侧只需驻留【一个】尺寸的 SD 字库实例(≈6-8KB), 不必为 12/14/16 各装一份
///   —— 换字号只在阅读正文侧生效, 界面不跟。
///   【改动注意】改成 16 → 需同时把 kUiFontSizes 里的 16pt 两条登记回来(否则 16pt 槽
///   中文没有 SD 全量字库, 只剩 flash 烘焙的 778 字集)。
constexpr uint8_t kUiOnlyPointSize = 14;

/// 界面【标题】的统一字体槽: 所有标题页共用一个, 改这一处即全局生效。
///   取值必须是"已注册 SD 中文兜底"的槽位(见 SdCardFontSystem.cpp 的 kUiFontSizes)。
constexpr int kUiTitleFontId = NOTOSANS_14_FONT_ID;
