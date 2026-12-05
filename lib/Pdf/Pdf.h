// Pdf.h —— PDF 文档解析器(只读子集) + 保版式页面渲染器
//
// 本文件引入的头文件及其提供的【宏 / 类型 / 函数】:
//   <cstdint>  —— uint8_t/uint16_t/uint32_t/int32_t/int64_t 等定宽整型
//   <memory>   —— std::unique_ptr(Impl 前置声明的 pimpl 句柄)
//   <string>   —— std::string(路径 / 标题 / 作者)
//   <vector>   —— std::vector(页码索引 / 字形宽度表)
//   GfxRenderer(h 前置声明) —— GfxRenderer 类(renderPage 的绘制目标)
//
// 【设计取向: 为什么不做"忠实字形光栅化"】
//   完整 PDF 渲染需要 Type1/TrueType/CFF 字形光栅器与 CMap/CID 体系, 本项目只有点阵字体
//   (NotoSans/NotoSerif 8~18pt), 没有可缩放字形光栅器, 故不追求按嵌入字体还原字形。
//   本实现走【保版式 + 字体替代】路线:
//     · 图像: 真实解码(DCTDecode→JPEGDEC; FlateDecode→原始位图), 按 CTM 落到原位置原尺寸;
//     · 文字: 按 Tm/Td 原坐标、Tf 原字号定位, 字符码经 ToUnicode/内置编码表解成 Unicode,
//             再用【最接近的字号】点阵字体绘制 —— 位置/字号/换行保真, 字形是被替代的;
//     · 路径: re/m/l/c/h + f/S/n 等常见算子, 用于表格线/底色块/下划线。
//
// 【内存取向】无 PSRAM(e39p1), DRAM 约 300KB:
//   · 内容流/图像一律【流式】解码(InflateStream::setFill + JPEGDEC 回调), 绝不整块进堆;
//   · xref 用定长条目数组 + 二分查找, 不建整份对象树;
//   · 渲染产物是 1bpp BMP 落 SD 缓存(/.aireader/pdf_<hash>/page_NNNN.bmp), 之后翻页只读文件。
//
// 【渲染产物落盘】本类只负责"把一页画进当前帧缓冲"; 由调用方(PdfReaderActivity)调用
//   ScreenshotUtil::saveFramebufferAsBmp() 落成 BMP —— 因为那个工具在 src/ 侧, lib 不宜反向依赖。

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class GfxRenderer;

// 【作用】"字号 → 点阵字体 id"的选择函数, 由调用方(src 侧)提供。
//   【为什么需要它】字体 id(NOTOSANS_14_FONT_ID 等)定义在 src/fontIds.h, 而 PlatformIO 给
//   lib/* 的编译命令里【没有 -Isrc】(实测 compile_commands.json 只有 -Ilib/xxx 与 libdeps),
//   所以 lib/Pdf 不能 include fontIds.h。选字体的策略(用哪个字号档、粗体还是常规)只能留在
//   src 侧, 以函数指针形式注入。
// 【入参】sizePx —— 该段文字在屏上的目标字号(像素, 已按页面缩放算好);
//        bold    —— 是否建议用粗体(PDF 字体名含 Bold/Black/Heavy 时为真)。
// 【返回值】int —— 字体 id(传给 GfxRenderer::drawText 的第一参)。
using PdfFontPicker = int (*)(float sizePx, bool bold);

class Pdf {
 public:
  // 【作用】构造解析器; 同时按 PDF 文件路径哈希推导出稳定缓存目录(与 Epub/Txt/Xtc 同约定)。
  // 【入参】path —— .pdf 绝对路径; cacheDir —— 缓存根目录(本项目恒为 "/.aireader")。
  // 【返回值】无(构造函数)。
  Pdf(std::string path, const std::string& cacheDir);

  // 【作用】析构: 释放内部解析器(xref 表 / 页索引 / 字体缓存)。
  // 【入参】无。【返回值】无。
  ~Pdf();

  // 内部持有裸资源与自引用结构, 禁止拷贝(与 Xtc/Epub 同约定)。
  Pdf(const Pdf&) = delete;
  Pdf& operator=(const Pdf&) = delete;

  // 【作用】打开 PDF 并解析 trailer / xref / 页树 / 文档信息。必须在其它方法之前调用。
  //         【不解码任何页面】, 因此打开很快(实测数十毫秒级), 页内容在首次翻到时才解。
  // 【入参】无。
  // 【返回值】bool —— true=解析成功(可用 getPageCount()); false=不是 PDF / xref 全损 / 页树为空。
  bool load();

  // 【作用】查询是否已成功 load() 过。
  // 【入参】无。【返回值】bool —— true=已加载。
  bool isLoaded() const;

  // 【作用】确保缓存目录存在(不存在则创建); 渲染前必须先调, 否则写 BMP 会失败。
  // 【入参】无。【返回值】无。
  void setupCacheDir() const;

  // 【作用】删除本书的缓存目录(含所有已渲染页 BMP、封面、缩略图)。
  //         由 BookCacheUtils::clearBookCache() 在删除/移动书籍时调用。
  // 【入参】无。【返回值】bool —— true=已删除或本就不存在; false=删除失败。
  bool clearCache() const;

  // 【作用】取 PDF 原文件绝对路径。【入参】无。【返回值】const std::string& —— 路径引用。
  const std::string& getPath() const;

  // 【作用】取本书缓存目录(形如 "/.aireader/pdf_<hash>")。
  // 【入参】无。【返回值】const std::string& —— 缓存目录路径引用。
  const std::string& getCachePath() const;

  // 【作用】取书名: 优先 /Info 的 /Title; 为空则回退文件名(去扩展名)。
  // 【入参】无。【返回值】std::string —— 书名(可能为空串)。
  std::string getTitle() const;

  // 【作用】取作者: /Info 的 /Author; 为空则返回空串。
  // 【入参】无。【返回值】std::string —— 作者(可能为空串)。
  std::string getAuthor() const;

  // 【作用】取总页数(来自页树, 已去重展开所有 /Kids 层级)。
  // 【入参】无。【返回值】uint32_t —— 页数; 未加载时为 0。
  uint32_t getPageCount() const;

  // 【作用】按当前页算阅读进度百分比(与 Xtc::calculateProgress 同语义: 1..100)。
  // 【入参】pageIndex —— 当前页下标(0 起)。
  // 【返回值】uint8_t —— 1..100 的进度; 页数为 0 时返回 0。
  uint8_t calculateProgress(uint32_t pageIndex) const;

  // 【作用】取第 index 页的缓存 BMP 路径(形如 ".../page_0042.bmp")。该文件可能尚不存在。
  // 【入参】index —— 页下标(0 起)。
  // 【返回值】std::string —— BMP 绝对路径。
  std::string getPageBmpPath(uint32_t index) const;

  // 【作用】判断第 index 页是否已渲染并缓存(存在即可直接读文件, 无需重解)。
  // 【入参】index —— 页下标(0 起)。
  // 【返回值】bool —— true=已缓存。
  bool isPageCached(uint32_t index) const;

  // 【作用】把当前帧缓冲【原样】存成第 index 页的 1bpp BMP 缓存。
  //   【为什么不复用 ScreenshotUtil::saveFramebufferAsBmp】那个工具会做 90° 逆时针旋转
  //   (为了让截图在 PC 上看是正向的), 而页缓存是要【原样读回来直接铺屏】的, 旋转过再读
  //   就得再转回来。这里按"屏上朝向"直接写(width=屏宽, height=屏高), 读写都是零旋转。
  //   【行序】BMP 规范是自下而上, 故写入时第 0 行放屏幕最后一行。
  //   【位约定】1=白、0=黑(与帧缓冲、createBmpHeader 的调色板一致), 因此是纯 memcpy 不取反。
  // 【入参】index —— 页下标; framebuffer —— 帧缓冲首址; width/height —— 逻辑画布尺寸。
  // 【返回值】bool —— true=写成功(false 时会删掉写坏的文件, 避免下次命中坏缓存)。
  bool savePageBmp(uint32_t index, const uint8_t* framebuffer, int width, int height) const;

  // 【作用】把第 index 页的 BMP 缓存【原样铺回帧缓冲】(renderPage 的快路径)。
  //   【为什么按行 memcpy 而不是 drawBitmap】drawBitmap 走通用缩放/裁剪路径, 逐像素算坐标;
  //   页缓存与画布【尺寸完全相同】, 直接按行 memcpy 快一个数量级, 且不额外占内存。
  // 【入参】renderer —— 绘制目标(提供帧缓冲首址); index —— 页下标;
  //        width/height —— 期望的画布尺寸(与缓存不符则拒绝, 防止朝向/分辨率变了画花)。
  // 【返回值】bool —— true=已铺好。
  bool drawPageBmp(GfxRenderer& renderer, uint32_t index, int width, int height) const;

  // 【作用】把第 index 页【画进当前帧缓冲】(调用方需先 clearScreen 铺白底)。
  //         绘制流程: 解析页对象 → 取 /MediaBox 与 /Rotate → 算"页→屏"缩放 → 流式解释内容流:
  //           · Do 图像 XObject: DCTDecode 走 JPEGDEC 直写帧缓冲; FlateDecode 按位深逐像素写;
  //           · 文字: 按 Tm/Td 落点, 解出 Unicode 后用最接近字号的点阵字体绘制;
  //           · 路径: 矩形/线段填充或描边(黑)。
  //         本方法是 const 但会写帧缓冲(帧缓冲不属于 Pdf 状态)。
  // 【入参】renderer —— 绘制目标(其当前朝向决定逻辑画布尺寸);
  //        index —— 页下标(0 起);
  //        canvasW/canvasH —— 逻辑画布宽高(一般传 renderer.getScreenWidth/Height());
  //        picker —— 字号→字体 id 的选择函数(见 PdfFontPicker 说明); 传 nullptr 则不画文字。
  // 【返回值】bool —— true=已绘制(至少解析到内容流); false=页越界 / 内容流缺失 / 解码失败。
  bool renderPage(GfxRenderer& renderer, uint32_t index, int canvasW, int canvasH, PdfFontPicker picker) const;

  // 【作用】取封面 BMP 路径。PDF 无内嵌封面概念, 这里【复用第 0 页的渲染缓存】作为封面
  //         (与"打开过就看得见封面"的直觉一致; 未打开过则文件不存在, 由调用方回退)。
  // 【入参】无。【返回值】std::string —— BMP 绝对路径(= getPageBmpPath(0))。
  std::string getCoverBmpPath() const;

  // 【作用】生成封面: PDF 无法凭空造封面, 仅当第 0 页已渲染缓存过才"生成成功"。
  //         这样 RecentBooksStore / SleepActivity 无需 renderer 也能拿到图(与 Xtc 行为一致)。
  // 【入参】无。【返回值】bool —— true=封面已存在; false=尚未渲染过第 0 页。
  bool generateCoverBmp() const;

  // 【作用】取缩略图路径模板(含 [HEIGHT] 占位符, 由 UITheme::getCoverThumbPath 替换实际高度)。
  // 【入参】无。【返回值】std::string —— 形如 ".../thumb_[HEIGHT].bmp"。
  std::string getThumbBmpPath() const;

  // 【作用】取指定高度的缩略图路径(占位符已替换)。
  // 【入参】height —— 目标高度(像素)。
  // 【返回值】std::string —— 形如 ".../thumb_180.bmp"。
  std::string getThumbBmpPath(int height) const;

  // 【作用】生成缩略图: 把第 0 页缓存 BMP 复制成 thumb_<height>.bmp。
  //         (不做重采样 —— 首页书的卡片会按 maxWidth/maxHeight 缩放绘制, 已缓存图直接复用即可。)
  // 【入参】height —— 目标高度(像素)。
  // 【返回值】bool —— true=已生成; false=第 0 页未缓存或写文件失败。
  bool generateThumbBmp(int height) const;

  // 【作用】取最后一次失败的原因(英文短句), 用于日志与界面提示; 成功时为 nullptr。
  // 【入参】无。【返回值】const char* —— 静态字符串, 不需调用方释放。
  const char* getLastError() const;

  // 【作用】判断【最近一次 renderPage】是否"降级渲染" —— 页内容流因堆不足等原因没能解压,
  //         只画出了未压缩的 Form XObject / 图像等残余内容(实机表现为"整页只剩左上角一小块")。
  //   【为什么需要】renderPage 只要解析到算子就返回 true, 降级页同样有墨点, 于是会被
  //         savePageBmp 当成正常页落进 SD 缓存; 此后每次翻到该页都走快路径 memcpy 这张坏图,
  //         【永远】不会再重解 —— 一次性故障被永久固化。调用方据此拒绝落缓存即可避免。
  // 【入参】无。
  // 【返回值】bool —— true=本页渲染不完整, 调用方【不应】把当前帧缓冲写进页缓存。
  bool lastPageDegraded() const;

  // 【作用】扫描第 1 页所有图片 XObject, 统计 progressive JPEG 数量(0=无 / >0=N 张不支持)。
  //   用途: 打开 PDF 加载完成后立即调一次, 若 > 0 则提示用户"PDF 包含 progressive JPEG, 固件不支持,
  //         请转 baseline JPEG"。比 B 方案的逐页占位框更早暴露问题 —— 用户进阅读器前就知道
  //         这本书大概率看不到图。复用 jpegPool_ + jpegReadCb/jpegSeekCb 流式检测 SOF marker,
  //         不渲染任何像素, 极快(单图 < 5ms)。
  //   【为什么只扫第 1 页】漫画 PDF 每页都引用同一张图资源, 扫一页足够; 文档型 PDF 偶尔不同
  //         页有不同图(这时 B 方案的逐页占位框兜底)。两路互补。
  // 【入参】无。
  // 【返回值】int —— progressive JPEG 数量; 0=无; -1=扫描失败(未 load / 堆不足)。
  int scanAndCountProgressiveImages();

  // pimpl 句柄: 解析器的全部状态(xref 表 / 页索引 / 对象流缓存)都在 Impl 里。
  //   【为什么放在 public 而不是 private】Pdf.cpp 里有大量自由函数(词法/解析/渲染)需要按
  //   `Pdf::Impl*` 传参; 若 Impl 声明在 private, 这些非成员函数无权引用该类型名(访问检查失败)。
  //   放到 public 不影响封装: Impl 是【不完整类型】, 外部既不能 sizeof 也不能访问其成员。
  struct Impl;

 private:
  std::unique_ptr<Impl> impl_;
};
