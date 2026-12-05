#pragma once
#include <HalStorage.h>

#include <memory>
#include <string>

#include "Block.h"

class ImageBlock final : public Block {
 public:
  ImageBlock(const std::string& imagePath, const std::string& srcPath, int16_t width, int16_t height);
  ~ImageBlock() override = default;

  const std::string& getImagePath() const { return imagePath; }
  int16_t getWidth() const { return width; }
  int16_t getHeight() const { return height; }

  bool imageExists() const;
  bool hasValidCache() const;
  bool needsDecode() const;
  void renderPlaceholder(GfxRenderer& renderer, int x, int y) const;
  static void clearSessionRenderFailures();

  // A page render draws its image up to ~13 times (BW double-refresh plus every
  // grayscale band pass), and each draw streams the whole .pxc off SD. The
  // first draw caches the pixel payload in RAM (chunked, heap-gated, falls back
  // to streaming when it doesn't fit); the reader calls this when the page
  // render completes so nothing stays resident between pages.
  static void releaseRenderCache();

  // Lazy extraction hook: the section build only header-probes images for their
  // dimensions; the file at imagePath is extracted out of the book on first
  // render, via this callback (function pointer + context, not std::function —
  // this is render-loop code). Registered by the reader activity that owns the
  // Epub, cleared on its exit.
  using ExtractFn = bool (*)(void* ctx, const char* srcPath, const char* destPath);
  static void setExtractor(void* ctx, ExtractFn fn);

  // Decode-time memory hook: the ~20KB JPEG decoder needs a contiguous DRAM block
  // that no-PSRAM boards (e39p1) often lack mid-render (largest contiguous ~17KB
  // after a text page). The reader activity wires this to release/restore the 52KB
  // _prevFb differential-baseline frame around the decode, mirroring PdfReaderActivity
  // and ImageViewerActivity. Function pointer + context, exactly like setExtractor.
  // `isPrefetch` distinguishes the off-screen Tier1 prewarm decode (ensureCached)
  // from the on-screen decode (render); the on-screen path also forces a clean GC
  // full clear so the reseeded baseline never ghosts the previous screen.
  using DecodeMemFn = void (*)(void* ctx, bool isPrefetch);
  static void setDecodeMemoryHook(void* ctx, DecodeMemFn before, DecodeMemFn after);

  BlockType getType() override { return IMAGE_BLOCK; }
  bool isEmpty() override { return false; }

  void render(GfxRenderer& renderer, const int x, const int y);

  // [Tier1] Off-screen pre-cache: ensure this image is decoded and its .pxc written,
  // WITHOUT painting the framebuffer (cacheOnly decode). Used by the reader's idle
  // prewarm so the next page is already a cache hit when the user turns to it.
  // Returns true if the .pxc now exists (was already cached, or we just built it).
  bool ensureCached(GfxRenderer& renderer) const;

  bool serialize(HalFile& file);
  static std::unique_ptr<ImageBlock> deserialize(HalFile& file);

 private:
  std::string imagePath;
  std::string srcPath;  // book-internal source href; empty once known-extracted
  int16_t width;
  int16_t height;

  static void* extractCtx;
  static ExtractFn extractFn;

  static void* decodeMemCtx;
  static DecodeMemFn decodeMemBefore;
  static DecodeMemFn decodeMemAfter;
};
