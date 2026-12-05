#include "EpdFontFamily.h"

const EpdFont* EpdFontFamily::getFont(const Style style) const {
  // Extract font style bits; render-time overlay bits do not affect font selection.
  const bool hasBold = (style & BOLD) != 0;
  const bool hasItalic = (style & ITALIC) != 0;

  if (hasBold && hasItalic) {
    if (boldItalic) return boldItalic;
    if (bold) return bold;
    if (italic) return italic;
  } else if (hasBold && bold) {
    return bold;
  } else if (hasItalic && italic) {
    return italic;
  }

  return regular;
}

void EpdFontFamily::getTextDimensions(const char* string, int* w, int* h, const Style style) const {
  getFont(style)->getTextDimensions(string, w, h);
}

const EpdFontData* EpdFontFamily::getData(const Style style) const { return getFont(style)->data; }

const EpdGlyph* EpdFontFamily::getGlyph(const uint32_t cp, const Style style) const {
  return getFont(style)->getGlyph(cp);
}

const EpdGlyph* EpdFontFamily::getGlyph(const uint32_t cp, const Style style,
                                        const EpdFontFamily*& outProvider) const {
  const EpdFont* f = getFont(style);
  if (f) {
    const EpdGlyph* g = f->getGlyph(cp);
    if (g) {
      outProvider = this;
      return g;
    }
  }
  // 主字体缺字 → 试回退字体。用 2 参版 getGlyph(只查回退字体自身、不再向下回退),
  // 既拿到字形又避免回退链成环(flashCjk14→拉丁字体→flashCjk14...)。
  if (fallback_) {
    outProvider = fallback_;
    return fallback_->getGlyph(cp, style);
  }
  outProvider = this;
  return nullptr;
}

bool EpdFontFamily::hasCodepoint(const uint32_t cp, const Style style) const {
  return getFont(style)->hasCodepoint(cp);
}

int8_t EpdFontFamily::getKerning(const uint32_t leftCp, const uint32_t rightCp, const Style style) const {
  return getFont(style)->getKerning(leftCp, rightCp);
}

uint32_t EpdFontFamily::applyLigatures(const uint32_t cp, const char*& text, const Style style) const {
  return getFont(style)->applyLigatures(cp, text);
}
