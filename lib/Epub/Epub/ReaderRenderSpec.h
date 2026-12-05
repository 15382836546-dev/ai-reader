#pragma once
#include <cstdint>

// The resolved text-rendering configuration a reader hands to the layout
// engine. Section-cache validation keys on every field: a section file built
// with a different spec is discarded and rebuilt.
//
// Build one via CrossPointSettings::readerRenderSpec(width, height), which
// fills every field: the settings-derived ones from the store, the viewport
// from the caller. Taking the viewport as arguments is what keeps a spec from
// existing in a half-filled state — the 0 defaults below are a last-resort
// backstop (a 0x0 viewport lays out nothing), not an invitation to omit it.
struct ReaderRenderSpec {
  int fontId = 0;
  float lineCompression = 1.0f;
  // [2026-11-26 v7.2 段间距三档复活] bool→uint8_t: 0=紧凑(无额外) / 1=标准(段间+半行) / 2=宽松(段间+全行)。
  //   2026-10-29 曾注释掉 spec 写入(无效开关), 现恢复且档位化。仍占 1 字节, SCT 头大小不变。
  uint8_t extraParagraphSpacing = 0;
  uint8_t paragraphAlignment = 0;
  uint16_t viewportWidth = 0;
  uint16_t viewportHeight = 0;
  bool hyphenationEnabled = false;
  // [2026-11-07] 原 embeddedStyle(书籍 CSS 样式开关)已随 CSS 样式布局整体移除 ——
  //   EPUB 渲染不再使用书的 CSS, 该字段从 section 头序列化与过期检查中一并删除。
  uint8_t imageRendering = 0;
  bool focusReadingEnabled = false;
  // [2026-11-26 v6·EPUB 版式接入] 词间距/字间距/段落缩进(面板设置 → spec → SCT 头校验自动失效重建)。
  //   wordSpacingScalePct = 50+SETTINGS.wordSpacingPct(100=正常空格宽); paraIndentChars 255=未设置哨兵。
  uint8_t wordSpacingScalePct = 100;
  uint8_t letterSpacingPx = 0;
  uint8_t paraIndentChars = 255;
};
