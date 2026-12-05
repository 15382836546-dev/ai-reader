/**
 * PdfReaderActivity.h
 *
 * PDF reader activity for CrossPoint Reader.
 *
 * 【为什么它是独立的 Activity, 而不是复用 Epub/Xtc 的阅读器】
 *   PDF 的内容模型与其它格式完全不同: 它不是一个"文字流 + 样式", 而是一份"页面绘图程序"
 *   (内容流里是一串绘图算子)。因此必须逐页【按原坐标重画】, 而不是排版重排。
 *
 * 【渲染与缓存模型】
 *   · 首次翻到某页: Pdf::renderPage() 把该页画进帧缓冲 → Pdf::savePageBmp() 落 SD 缓存;
 *   · 之后回到该页: Pdf::drawPageBmp() 直接按行 memcpy 铺回帧缓冲(零解码, 几十毫秒)。
 *   这样既解决了"无 PSRAM 下整页解码吃内存", 也解决了"每次翻回上一页都要重解"的卡顿。
 *
 * 【字形是替代的, 版式是保真的】
 *   项目只有点阵字体(NotoSans 12/14/16/18), 没有 TrueType/CFF 字形光栅器, 所以字形用最接近
 *   字号的点阵字体替代; 但位置、字号、换行、图片全部按 PDF 原始坐标还原(见 lib/Pdf/Pdf.h 顶部)。
 */

#pragma once

#include <Pdf.h>

#include <memory>
#include <string>

#include "EndOfBookOptions.h"
#include "PdfReaderMenuActivity.h"
#include "activities/Activity.h"

class PdfReaderActivity final : public Activity {
  std::unique_ptr<Pdf> pdf;

  uint32_t currentPage = 0;
  int pagesUntilFullRefresh = 0;
  // 全书读完后的"下一本"建议菜单(与 Xtc 阅读器共用同一组件)
  EndOfBookOptions endOfBookOptions;

  // [2026-09-10] PDF 格式扫描结果(由 onEnter 调用 pdf->scanAndCountProgressiveImages 填充):
  //   0 = 全部 baseline JPEG, 正常进入阅读; > 0 = 第 1 页有 N 张 progressive JPEG,
  //   渲染会大量白屏/占位框, 需先弹"PDF 不支持, 请转换"提示; -1 = 扫描失败, 保守放行。
  //   unsupportedFormatShown_ 用来 render() 入口短路, 避免已显示提示页时还跑 renderPage 占屏。
  int progressiveImageCount_ = 0;
  bool unsupportedFormatShown_ = false;

  // [2026-09-11] 自动翻页: 间隔(秒, 0=关, 2..60=每 N 秒翻页); 上次自动翻页的时间戳(用于节流)。
  uint8_t autoTurnOption_ = 0;
  uint32_t autoTurnLastMs_ = 0;
  // [2026-09-11] 累计阅读时长: 本书已存秒数(退出时落盘) + 本次会话起点(用于菜单统计与累加)。
  uint32_t readingSecondsTotal_ = 0;
  uint32_t sessionStartMs_ = 0;
  // [2026-09-11] 临时提示(toast): toastMsg_ 非空且 millis() < toastUntilMs_ 时, render 叠绘提示、loop 吞输入。
  std::string toastMsg_;
  uint32_t toastUntilMs_ = 0;

  void renderPage();
  void renderStatusBar() const;
  void saveProgress() const;
  void loadProgress();

  // [2026-09-11] 短按确认键 → 打开 PDF 阅读器菜单(截图同款)
  void openReaderMenu();
  // [2026-09-11] 菜单返回后按选中动作分发(蓝牙提示 / 无章节提示 / 壁纸 / 跳转 / 退出阅读)
  void onReaderMenuConfirm(PdfReaderMenuActivity::MenuAction action);
  // [2026-09-11] 临时提示(toast): 任意键或 2 秒后自动消失
  void showToast(const char* msg);
  // [2026-09-11] 分块拷贝文件(SD 上把当前页缓存 BMP 复制成休眠壁纸)
  static bool copyFile(const char* src, const char* dst);
  // [2026-09-11] 把当前页缓存 BMP 存为 /.aireader/sleep_wallpaper.bmp 并切到 Custom 休眠模式
  bool setCurrentPageAsSleepWallpaper();
  // [2026-09-11] 累计阅读时长: 从本书缓存目录读/写(4 字节秒数)
  uint32_t loadReadingSeconds() const;
  void saveReadingSeconds(uint32_t totalSeconds);
  // [2026-09-11] 自动翻页: 间隔(秒) → 翻页间隔毫秒数(0=关)
  uint32_t autoTurnIntervalMs() const;

  // 【作用】PdfFontPicker 的实现: 把 PDF 里的目标字号映射成项目里存在的点阵字体 id。
  //   【为什么必须是静态自由函数】lib/Pdf 编译时【没有 -Isrc】的头文件搜索路径(实测
  //   compile_commands.json 只给 -Ilib/xxx), 拿不到 fontIds.h 里的字体 id 宏。所以选字体
  //   这件事只能留在 src 侧, 以函数指针注入给 Pdf::renderPage()。
  // 【入参】sizePx —— 该段文字在屏上的目标像素字号(已按页面缩放算好);
  //        bold —— PDF 字体名是否含 Bold/Black/Heavy(本项目点阵字体无粗体变体, 暂忽略)。
  // 【返回值】int —— 字体 id(传给 GfxRenderer::drawText)。
  static int pickFont(float sizePx, bool bold);

 public:
  PdfReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::unique_ptr<Pdf> pdf,
                    int initialRefreshCountdown)
      : Activity("PdfReader", renderer, mappedInput),
        pdf(std::move(pdf)),
        pagesUntilFullRefresh(initialRefreshCountdown) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

  bool isReaderActivity() const override { return true; }

  // 【作用】自动翻页期间阻止系统定时关机/自动休眠。
  //   PDF 自动翻页(autoTurnOption_>0)是纯定时器翻页, 不产生按键/触摸/倾角/晃动等用户活动信号,
  //   main.cpp:2294 的续期条件抓不到 → 读到一半会被 enterDeepSleep 打断。返回 true 后
  //   main.cpp:2296 每帧把 lastActivityTime 钉在当下(=休眠计时关闭); 关掉自动翻页或退出本页后
  //   返回 false, 计时从最后一次续期时刻重新计满(默认 5 分钟 / POWCHECK 1 分钟)。
  // 【入参】无。
  // 【返回值】bool —— true=自动翻页开启(autoTurnOption_ 为间隔秒数, 0=关), 禁止自动休眠;
  //                   false=未开自动翻页, 保持默认休眠策略。
  bool preventAutoSleep() override { return autoTurnOption_ > 0; }

  bool handleForcedRefresh() override {
    {
      RenderLock lock(*this);
      pagesUntilFullRefresh = 1;
    }
    requestUpdate();
    return true;
  }

  ScreenshotInfo getScreenshotInfo() const override;
};
