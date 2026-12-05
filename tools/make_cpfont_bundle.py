#!/usr/bin/env python3
"""Pack per-size v4 .cpfont files into a single multi-size .font bundle.

Usage:
    python3 tools/make_cpfont_bundle.py <input_dir> [--output <path>] [--family <name>]

<input_dir> must contain v4 files named <Family>_<size>.cpfont
(e.g. MaShanZheng_14.cpfont). All sizes found are packed, sorted ascending.
Default output: <Family>.font next to <input_dir>.

Bundle layout (all little-endian):

  Bundle header (16 bytes):
    magic       8s   b"CPBUNDLE"
    version     u16  = 1
    sizeCount   u16
    reserved    u32  = 0

  Size TOC (sizeCount * 8 bytes), per entry:
    pointSize    u8
    reserved     3 bytes (zero)
    sectionBase  u32   absolute offset of this size's section in the file

  Size section i: a complete v4 .cpfont payload (32-byte header + style TOC +
  data sections), EXCEPT each style TOC entry's dataOffset (u32 @ +24, absolute
  in the original file) is rewritten to its absolute offset in the bundle
  (original value + sectionBase). Everything else is byte-identical to v4, so
  the firmware loader can reuse the whole v4 parsing path after seeking to
  sectionBase: intervals/glyphs/kern/bitmap offsets are all derived from
  dataOffset at load time, and glyph->bitmap offsets are relative.

Sections are 4-byte aligned for cleanliness (not strictly required).

Verification: after writing, the bundle is re-read and each section's header
magic/version, TOC dataOffset bounds, and the derived section-offset chain
(intervals -> kern -> bitmap) are validated against the file size.
"""

import argparse
import re
import struct
import sys
from pathlib import Path

BUNDLE_MAGIC = b"CPBUNDLE"
BUNDLE_VERSION = 1
BUNDLE_HEADER_SIZE = 16
SIZE_TOC_ENTRY_SIZE = 8
SIZE_TOC_FORMAT = "<B3xI"  # pointSize + pad3 + sectionBase
SIZE_TOC_FORMAT_SIZE = 8

CPFONT_MAGIC = b"CPFONT\0\0"
CPFONT_HEADER_SIZE = 32
CPFONT_STYLE_TOC_ENTRY_SIZE = 32
CPFONT_TOC_FORMAT = "<B3xIIBhhHHBBBI4x"
assert struct.calcsize(CPFONT_TOC_FORMAT) == CPFONT_STYLE_TOC_ENTRY_SIZE
# Offsets inside a style TOC entry
TOC_STYLE_ID = 0
TOC_INTERVAL_COUNT = 4
TOC_GLYPH_COUNT = 8
TOC_DATA_OFFSET = 24


def parse_size(path: Path):
    m = re.fullmatch(r"(?P<base>.+)_(?P<size>\d{1,3})\.cpfont", path.name)
    if not m:
        return None
    size = int(m.group("size"))
    if not (1 <= size <= 255):
        return None
    return m.group("base"), size


def load_payload(path: Path, expected_family: str):
    data = path.read_bytes()
    if len(data) < CPFONT_HEADER_SIZE:
        raise SystemExit(f"{path.name}: file too small ({len(data)} bytes)")
    if data[:8] != CPFONT_MAGIC:
        raise SystemExit(f"{path.name}: bad magic {data[:8]!r} (expected {CPFONT_MAGIC!r})")
    version = struct.unpack_from("<H", data, 8)[0]
    if version != 4:
        raise SystemExit(f"{path.name}: unsupported cpfont version {version} (expected 4)")
    style_count = data[12]
    if style_count == 0 or style_count > 4:
        raise SystemExit(f"{path.name}: invalid styleCount {style_count}")
    min_end = CPFONT_HEADER_SIZE + style_count * CPFONT_STYLE_TOC_ENTRY_SIZE
    if len(data) < min_end:
        raise SystemExit(f"{path.name}: truncated TOC")
    for i in range(style_count):
        off = CPFONT_HEADER_SIZE + i * CPFONT_STYLE_TOC_ENTRY_SIZE
        style_id = data[off + TOC_STYLE_ID]
        if style_id >= 4:
            raise SystemExit(f"{path.name}: invalid styleId {style_id} in TOC {i}")
    return data, style_count


def relocate(payload: bytearray, style_count: int, section_base: int):
    """Rewrite each style TOC dataOffset from file-absolute to bundle-absolute."""
    for i in range(style_count):
        off = CPFONT_HEADER_SIZE + i * CPFONT_STYLE_TOC_ENTRY_SIZE
        (old,) = struct.unpack_from("<I", payload, off + TOC_DATA_OFFSET)
        new = old + section_base
        struct.pack_into("<I", payload, off + TOC_DATA_OFFSET, new)


def align4(n: int) -> int:
    return (n + 3) & ~3


def build(entries):
    """entries: list of (size, payload(bytearray), style_count) sorted by size.
    Returns (bundle_bytes, layout list)."""
    n = len(entries)
    header_size = BUNDLE_HEADER_SIZE + n * SIZE_TOC_ENTRY_SIZE
    bases = []
    cur = align4(header_size)
    for size, payload, _ in entries:
        bases.append(cur)
        cur = align4(cur + len(payload))

    out = bytearray(cur)
    # Bundle header
    struct.pack_into("<8sHHI", out, 0, BUNDLE_MAGIC, BUNDLE_VERSION, n, 0)
    # Size TOC
    for idx, (size, _, _) in enumerate(entries):
        struct.pack_into(SIZE_TOC_FORMAT, out, BUNDLE_HEADER_SIZE + idx * SIZE_TOC_ENTRY_SIZE, size, bases[idx])
    # Sections with relocated TOCs
    for idx, (size, payload, style_count) in enumerate(entries):
        relocate(payload, style_count, bases[idx])
        out[bases[idx]:bases[idx] + len(payload)] = payload

    layout = [(size, base, len(payload)) for (size, payload, _), base in zip(entries, bases)]
    return out, layout


def verify(bundle: bytes, layout):
    total = len(bundle)
    for size, base, plen in layout:
        if base + plen > total:
            raise SystemExit(f"verify: size {size} section overruns file")
        if bundle[base:base + 8] != CPFONT_MAGIC:
            raise SystemExit(f"verify: size {size} section magic mismatch at {base}")
        version = struct.unpack_from("<H", bundle, base + 8)[0]
        if version != 4:
            raise SystemExit(f"verify: size {size} section version {version}")
        style_count = bundle[base + 12]
        for i in range(style_count):
            off = base + CPFONT_HEADER_SIZE + i * CPFONT_STYLE_TOC_ENTRY_SIZE
            (iv_count,) = struct.unpack_from("<I", bundle, off + TOC_INTERVAL_COUNT)
            (glyph_count,) = struct.unpack_from("<I", bundle, off + TOC_GLYPH_COUNT)
            (data_off,) = struct.unpack_from("<I", bundle, off + TOC_DATA_OFFSET)
            if data_off <= base or data_off >= total:
                raise SystemExit(
                    f"verify: size {size} style {i} dataOffset {data_off} out of bounds")
            # Re-derive the section chain exactly like firmware
            # computeStyleFileOffsets(): intervals -> kernLeft -> kernRight ->
            # kernMatrix -> ligature -> bitmap.
            (k_l, k_r) = struct.unpack_from("<HH", bundle, off + 17)
            k_lc = bundle[off + 21]
            k_rc = bundle[off + 22]
            (lig,) = struct.unpack_from("<B", bundle, off + 23)
            bitmap_off = (data_off + iv_count * 12
                          + k_l * 4 + k_r * 4
                          + k_lc * k_rc + lig * 8)
            if bitmap_off > total:
                raise SystemExit(
                    f"verify: size {size} style {i} bitmap offset {bitmap_off} beyond EOF")
            if glyph_count == 0 or iv_count == 0:
                print(f"  warn: size {size} style {i} empty (iv={iv_count}, gl={glyph_count})",
                      file=sys.stderr)
    print(f"verify OK: {len(layout)} size section(s), file {total} bytes")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input_dir", type=Path, help="directory containing <Family>_<size>.cpfont")
    ap.add_argument("--output", type=Path, default=None, help="output .font path")
    ap.add_argument("--family", default=None, help="override family name")
    args = ap.parse_args()

    if not args.input_dir.is_dir():
        raise SystemExit(f"not a directory: {args.input_dir}")

    found = {}
    family = args.family
    for p in sorted(args.input_dir.iterdir()):
        parsed = parse_size(p) if p.is_file() else None
        if not parsed:
            continue
        base, size = parsed
        if family is None:
            family = base
        elif family != base:
            raise SystemExit(f"mixed families in input: {family!r} vs {base!r} ({p.name})")
        found[size] = p

    if not found:
        raise SystemExit(f"no <Family>_<size>.cpfont files in {args.input_dir}")

    entries = []
    for size in sorted(found):
        payload, style_count = load_payload(found[size], family)
        print(f"  {found[size].name}: {len(payload)} bytes, {style_count} style(s)")
        entries.append((size, bytearray(payload), style_count))

    bundle, layout = build(entries)

    out_path = args.output or args.input_dir.parent / f"{family}.font"
    out_path.write_bytes(bundle)
    print(f"wrote {out_path} ({len(bundle)} bytes)")
    for size, base, plen in layout:
        print(f"  size {size:>2}: base=0x{base:X} len={plen}")
    verify(bytes(bundle), layout)


if __name__ == "__main__":
    main()
