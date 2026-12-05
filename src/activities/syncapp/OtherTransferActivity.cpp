#include "OtherTransferActivity.h"

#include <GfxRenderer.h>
#include <HalDisplay.h>  // 全局 display 对象: setBaselessMode()/forceFullClearNext()/ensurePrevFrameBuffer()
#include "SilentRestart.h"  // silentRestart(): 低堆恢复失败兜底(软重启整理堆碎片, 跳过启动屏直进主页)
#include <WiFi.h>

#include <cstdio>

#include "components/UITheme.h"
#include "activities/network/CrossPointWebServerActivity.h"
#include "fontIds.h"
#include <I18n.h>        // tr(id) 宏: 展开为 I18n::getInstance().get(StrId::id)，自动为裸标识符补全 StrId:: 前缀
#include "I18nKeys.h"    // StrId 枚举: STR_OTHER_TRANSFER 等字符串 ID 定义

// ===========================================================================
// OtherTransferActivity — 实现
// ===========================================================================
//
// 整体布局(按 2026-09-14 用户截图调整):
//   ┌─────────────────────────────────────┐
//   │  [Header] 已启动热点 / 热点已关闭   │  由 AP 是否开启决定
//   │                                     │
//   │  [10pt 居中]  WiFi 传书步骤         │  y = title 下方起, 逐行 wrap+居中
//   │  [10pt 居中]  TF 卡传书步骤         │
//   │                                     │
//   │  [底部 drawButtonHints] Back/Confirm│
//   └─────────────────────────────────────┘
//
// 文案来源(截图 2026-09-14):
//   WiFi 传书:
//     请按以下步骤操作:
//     1.手机开WiFi,找到'AI-Reader'热点        ← 热点名保持 AI-Reader 不变
//     2.输入密码:12345678,完成连接
//     3.手机打开浏览器,输入地址
//       :192.168.x.x                         ← IP 动态取 WiFi.softAPIP(), 独占一行
//     4.点击"文件管理">进入>右上角X>选取文件>上传
//   TF 卡传书:
//     1.阅读器上方为TF卡槽,请在关机状态下,手指向内轻顶取出TF卡
//     2.用读卡器拷贝文件,再将卡插回,重启机器即可
//
// 所有文案走 i18n yaml; 中文简体(zh)按截图填, 英文(en)为默认回退。
// ===========================================================================

void OtherTransferActivity::onEnter() {
  Activity::onEnter();
  // [2026-09-15 优化] 进入即进入"无基准全刷"模式: 释放 52KB _prevFb(本页虽不建 Web 服务,
  //   但 Confirm 会跳 CrossPointWebServerActivity 起热点, 提前释放让后续流程堆更宽裕), 且后续全刷。
  //   退出时 onExit 调 setBaselessMode(false) 恢复。
  display.setBaselessMode(true);
  // [2026-11-09 黑基准差分·对齐电脑传输] 与 CrossPointWebServerActivity/PhoneTransferActivity
  //   同款: 控制器 old RAM(0x10) 建立帧写一次全黑, 此后恒黑不重写; 每帧只写新帧(0x13),
  //   DU 差分 → 内容更新只有变化像素翻转(~410ms), 不再每帧 GC 黑闪。必须在
  //   setBaselessMode(true) 之后调用(本模式不使用 _prevFb)。建立帧: 面板已有同画面时走
  //   静默建立(零闪), 内容变化时走一次 GC; Confirm 跳 CrossPointWebServerActivity 走
  //   startActivityForResult(本页留栈, onExit 不调用): 本页黑基标志保持 true, 该页 onEnter 的
  //   setBlackBaseMode(true) 因幂等早退(FreeInkDisplay.cpp:666)不重置 established, 台账无缝
  //   延续; 返回时该页 onExit 关黑基+重建 _prevFb, 本页回落 _prevFb 差分(正确无害);
  //   空闲断屏/异常 RST 由 main.cpp
  //   门控 + FreeInkDisplay _panelResetPending 安全网全局兜底, 与电脑传输完全一致。
  display.setBlackBaseMode(true);
  requestUpdate();
}

void OtherTransferActivity::onExit() {
  Activity::onExit();

  // [2026-09-22 修复] 退出 baseless 模式后必须立即确认能重建 52KB _prevFb 差分基准:
  //   setBaselessMode(false) 仅清标志不重建; 若堆已碎片化(largest<52KB)导致分配失败,
  //   立即 silentRestart() 整理堆碎片(与 ImageViewer 等 onExit 守卫一致, 避免永久全刷)。
  // [2026-11-09 黑基准差分] 先退出黑基模式再退出 baseless(顺序与 EPUB/电脑传输 onExit 一致):
  //   setBlackBaseMode(false) 恢复驱动"prev==nullptr 写全白"的默认语义 —— 若遗漏, 后续
  //   baseless 全刷路径 prev 恒被跳过 0x10 写入, 控制器 old RAM 残留黑基准, 下个界面的
  //   全刷/差分基准全错(白底内容黑差分 → 大面积反向驱动)。
#ifdef FLASH_SOFT_DU
  // [2026-11-10 黑基常开化] 黑基为全局默认, 退出【不关】(下一页无缝衔接黑基差分);
  //   ensure/forceFullClear 白底重建块跳过(黑基下 ensure 恒 true 不分配, 52KB 退休)。
  //   baseless 标志照常复位(幂等, 黑基分支不消费它)。
  display.setBaselessMode(false);
  display.releasePrevFrameBuffer();
#else
  display.setBlackBaseMode(false);
  display.setBaselessMode(false);
  if (display.ensurePrevFrameBuffer()) {
    display.forceFullClearNext();
    LOG_INF("OTHERXFER", "restored _prevFb on exit, forceFullClearNext armed");
  } else {
    LOG_ERR("OTHERXFER", "failed to restore _prevFb on exit (heap fragmented), silent restart");
    silentRestart();
    return;
  }
#endif

  // 本页不做任何网络操作(onEnter/render 都是只读查 WiFi.getMode 与 WiFi.softAPIP),
  // 退出时不强制关 AP —— AP 由 CrossPointWebServerActivity 用户手动控制(更符合用户预期)。
}

// ===========================================================================
// 输入循环
// ===========================================================================
void OtherTransferActivity::loop() {
  // Back: 退出回 SyncApp。
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    finish();
    return;
  }

  // Confirm: 跳 CrossPointWebServerActivity(用户进它的菜单会选 AP 模式启动热点)。
  //   复用现有 ActivityManager 栈(startActivityForResult), Back 后回到本指南页。
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    startActivityForResult(std::make_unique<CrossPointWebServerActivity>(renderer, mappedInput),
                           [this](const ActivityResult&) { requestUpdate(); });
    return;
  }
}

// ===========================================================================
// 渲染
// ===========================================================================
void OtherTransferActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const int centerX = pageWidth / 2;
  const auto& theme = UITheme::getInstance();
  const auto metrics = theme.getMetrics();

  // ── 顶部标题栏: 页面标题"其他传输方式" + AP 状态放右侧 ────────────────────
  const wifi_mode_t mode = WiFi.getMode();
  const bool apActive = (mode & WIFI_MODE_AP);
  IPAddress apIP = WiFi.softAPIP();

  // 标题栏: 左侧页面标题, 右侧显示 AP 是否已启动(已启动热点 / 热点已关闭)。
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                 tr(STR_OTHER_TRANSFER_METHODS),
                 apActive ? tr(STR_ACCESS_POINT_ACTIVE) : tr(STR_ACCESS_POINT_OFF));

  // ── 正文: 10pt 居中多行(按截图分两段) ──────────────────────────────────────
  const int contentFont = UI_12_FONT_ID;
  const int lineH = renderer.getLineHeight(contentFont);
  // [2026-09-16 修复] 中文文案经 fallback 改走 14pt CJK 字体, 字形比拉丁 UI_10 高, 整段显得更挤。
  //   按语言在"段落(段间空行)"处额外加 15px: 仅中文加, 英文不变; 不加到每行(否则 +15/行 会与
  //   768px 屏高冲突, 截断底部 TF 卡步骤 —— 用户确认只加段落间距)。
  //   [2026-10-26] 日文已移除, CJK 语言只剩 ZH。
  const Language curLang = I18n::getInstance().getLanguage();
  const bool isCjkLang = (curLang == Language::ZH);
  const int cjkExtra = isCjkLang ? 15 : 0;
  const int maxW = pageWidth - 2 * (metrics.contentSidePadding + 8);
  int y = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing + 20;

  // 步骤 3 的 IP 动态取 WiFi.softAPIP()(本工程未调 softAPConfig, ESP-IDF 默认 192.168.4.1);
  // mDNS 兜底来自 AP_HOSTNAME="ai-reader"(CrossPointWebServerActivity.cpp, 原值 "crosspoint")。
  std::string ipStr;
  if (apActive && apIP != IPAddress(0, 0, 0, 0)) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%u.%u.%u.%u", apIP[0], apIP[1], apIP[2], apIP[3]);
    ipStr = buf;
  } else {
    ipStr = "<start AP first>";
  }

  // [2026-09-17] 步骤 3 合并"浏览器地址"与动态 IP, 一并提示 ai-reader.local 与 IP 两种访问方式
  // (ai-reader.local 在 AP/热点模式下已由 mDNS(AP_HOSTNAME="ai-reader")广播, 且与 IP 等价可达,
  //  见 CrossPointWebServerActivity::startAccessPoint 的 restartMdns + catch-all DNS)。
  // 原独立 ":<ip>" 行与第 4 点"点击文件管理..."已删除(用户要求精简)。
  const std::string step3Browse =
      std::string(tr(STR_OTHER_TRANSFER_STEP3_BROWSE_PREFIX)) + ipStr +
      tr(STR_OTHER_TRANSFER_STEP3_BROWSE_SUFFIX);

  std::vector<std::string> lines = {
      tr(STR_OTHER_TRANSFER_HEADER),                 // WiFi传书:
      tr(STR_OTHER_TRANSFER_FOLLOW_STEPS),           // 请按以下步骤操作:
      tr(STR_OTHER_TRANSFER_STEP1_CONNECT),          // 1.手机开WiFi,找到'AI-Reader'热点
      tr(STR_OTHER_TRANSFER_STEP2_PASSWORD),         // 2.输入密码:12345678,完成连接
      step3Browse,                                    // 3.手机打开浏览器输入http://ai-reader.local/或http://<ip>访问
      // (原第 4 点 STR_OTHER_TRANSFER_STEP4_MANAGER 已删除: 2026-09-17)

      "",  // 空行分段
      tr(STR_OTHER_TRANSFER_TF_TITLE),    // TF卡传书:
      tr(STR_OTHER_TRANSFER_TF_STEP1),    // 1.阅读器上方为TF卡槽...
      tr(STR_OTHER_TRANSFER_TF_STEP2),    // 2.用读卡器拷贝文件...
  };

  // ── 方向 B 修复: 绘制前预取 fallback 字体(UI_12_FONT_ID 的 SD 卡 CJK 回退字体) ──
  // 本屏含约 40+ 个不重复 CJK 字形。若不预取, 逐字绘制时会命中 SdCardFont::onGlyphMiss
  // (8 槽 overflow ring, 每 miss 一次重开 .cpfont + 2 次 seek + 2 次 read + new/delete),
  // 不重复字形 > 8 → ring 反复淘汰重读 → 单帧 ~6991ms → 超过 5s TWDT → 设备重启(见 2026-09-12 复盘)。
  // 这里把本屏全部文本一次性 prewarm 进 SD 回退字体的 miniData 持久缓存, 绘制时直接命中缓存、
  // 不再逐字 onGlyphMiss。动态 CJK(如未来的文件名/书名)仍走 SD 字体, 显示正常(方向 A 回退已确认)。
  // 安全 no-op: 若 UI_12_FONT_ID 无 SD 回退(纯英文固件/未插 SD 卡), prewarmFallbackFont 直接返回。
  // styleMask=0x01 → 仅预热 REGULAR(本屏 drawText 全用 EpdFontFamily::REGULAR)。
  {
    std::string combined;
    combined.reserve(512);
    for (const auto& ln : lines) {
      combined += ln;
      combined += '\n';
    }
    renderer.prewarmFallbackFont(contentFont, combined.c_str(), 0x01);
  }

  // 按词换行后居中绘制
  for (const auto& raw : lines) {
    // 空行当成纯分隔: 仍占一行高度(避免贴在一起)。
    if (raw.empty()) {
      y += lineH + cjkExtra;  // 段落分隔: 空一整行, 让 WiFi/TF 两段更透气(中文额外 +15px)
      continue;
    }
    const std::vector<std::string> wrapped = wrapText(raw, maxW, contentFont);
    for (const auto& ln : wrapped) {
      const int w = renderer.getTextWidth(contentFont, ln.c_str(), EpdFontFamily::REGULAR);
      renderer.drawText(contentFont, centerX - w / 2, y, ln.c_str(), true, EpdFontFamily::REGULAR);
      y += lineH + 40;  // 行间距加大, 避免 e-ink 小屏上文字贴在一起
    }

    // 防止步骤塞到 drawButtonHints: 若 y 已超过 pageHeight-buttonHints 高度, 跳出。
    // (主题一般 button hints 在底部 30-50px, 留 60px 缓冲)
    constexpr int kBottomReservedPx = 60;
    if (y + lineH + 4 > pageHeight - kBottomReservedPx) {
      break;
    }
  }

  // ── 底部按钮提示(Back / Confirm) ────────────────────────────────────────
  // Confirm 文案根据 AP 是否已启动切换: 已启动提示 "Open Web UI" 再次拉起(已开情况下用户多半要
  // 重新确认地址或重新拉起服务), 未启动提示 "Open AP Mode" 唤起 CrossPointWebServerActivity 让用户选 AP。
  const char* confirmLabel = apActive ? tr(STR_OPEN_WEB_UI) : tr(STR_OPEN_AP_MODE);
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), confirmLabel, "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}

// ===========================================================================
// 渲染辅助
// ===========================================================================

// 【作用】按词换行(超长单词硬断), 适配 maxW 居中显示。算法与 SystemUpdateActivity::wrapText 同步,
//         为避免文件级互相依赖, 保留本地副本; 两份实现共享 review。
// 【入参】text —— 原文; maxW —— 最大像素宽; fontId —— 字体 id(决定字符宽)。
// 【返回值】std::vector<std::string> —— 逐行文本。
std::vector<std::string> OtherTransferActivity::wrapText(const std::string& text, int maxW, int fontId) const {
  std::vector<std::string> lines;
  std::string cur;
  size_t i = 0;
  const size_t n = text.size();
  while (i < n) {
    // 跳过空白
    while (i < n && (text[i] == ' ' || text[i] == '\n' || text[i] == '\t')) ++i;
    if (i >= n) break;
    // 取一个词
    size_t j = i;
    while (j < n && text[j] != ' ' && text[j] != '\n' && text[j] != '\t') ++j;
    std::string word = text.substr(i, j - i);
    i = j;

    // 单词本身超过行宽 → 硬断成多块
    if (renderer.getTextWidth(fontId, word.c_str(), EpdFontFamily::REGULAR) > maxW) {
      if (!cur.empty()) {
        lines.push_back(cur);
        cur.clear();
      }
      std::string chunk;
      for (char c : word) {
        std::string test = chunk + c;
        if (renderer.getTextWidth(fontId, test.c_str(), EpdFontFamily::REGULAR) > maxW && !chunk.empty()) {
          lines.push_back(chunk);
          chunk.clear();
        }
        chunk += c;
      }
      cur = chunk;  // 余下部分作为下一行起点
      continue;
    }

    // 普通词: 试着接上行
    std::string test = cur.empty() ? word : cur + " " + word;
    if (renderer.getTextWidth(fontId, test.c_str(), EpdFontFamily::REGULAR) > maxW) {
      lines.push_back(cur);
      cur = word;
    } else {
      cur = test;
    }
  }
  if (!cur.empty()) lines.push_back(cur);
  if (lines.empty()) lines.push_back("");
  return lines;
}
