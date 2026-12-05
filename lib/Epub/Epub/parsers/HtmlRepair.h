#pragma once
#include <cstdint>
#include <string>

// Streaming, low-RAM normalizer for abnormal EPUB chapter HTML so the strict
// Expat XML parser (ChapterHtmlSlimParser) accepts it. It is a byte-for-byte
// no-op on already-valid XHTML, so compliant books pay nothing at all.
//
// Two repairs -- the only fatal breakages Expat hits on this firmware:
//   1. Unquoted attribute values:  filepos=0000000234  ->  filepos="0000000234"
//      (this is exactly what mobiunpack / KindleUnpack emit for <reference>)
//   2. Stray '&' not forming a valid entity:  AT&T  ->  AT&amp;T
//      (a bare '&' is "not well-formed (invalid token)" for Expat; valid
//       entities like &amp; / &nbsp; / &#160; are left untouched and handled
//       downstream by defaultHandlerExpand)
//
// The file is processed in fixed-size chunks with a small cross-chunk state
// machine (no DOM, no whole-file buffering) so it fits the device's DRAM budget
// even for a ~780KB single-line spine.
class HtmlRepair {
 public:
  // Reads inPath, writes a normalized copy to outPath. Returns true iff the
  // output differs from the input (a repair was actually applied). Returns
  // false if the input was already well-formed OR an I/O error occurred; in
  // that case the (possibly created) outPath is removed and the caller should
  // treat the source as unrepairable.
  static bool repairFile(const std::string& inPath, const std::string& outPath);
};
