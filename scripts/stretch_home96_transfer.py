#!/usr/bin/env python3
"""Vertical-stretch regenerator for the home-menu 96px Transfer icon.

The home "Cloud" tile (HomeActivity menuIcons[3] = UIIcon::Transfer) renders
TransferIcon96 (src/components/icons/home96.h). At 96px the glyph is the
flattest of the four home icons (78 wide x 54 tall on screen) and the user
asked to stretch it vertically ("上下拉开一点").

Pipeline (screen orientation):
  1. decode TransferIcon96 from home96.h -> binary 96x96 screen grid
     (storage is MSB-first, bit 0 = ink, storage(row,col) -> screen(95-row, col))
  2. vertical box resample: glyph height 54 -> 68 (factor ~1.26), width and
     vertical center unchanged; each output row averages the source rows it
     covers, threshold 50% -> clean 1px steps, no dither speckle
  3. re-pack to storage orientation and replace the TransferIcon96 array in
     home96.h (12 bytes per line, same style as the existing entries)
"""

import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
HOME96 = REPO / "src" / "components" / "icons" / "home96.h"
ICON_NAME = "TransferIcon96"
TARGET_HEIGHT = 68  # was 54 on screen; Book=64, Folder=54, Settings=46


def parse_storage_grid(header: str, name: str, size: int) -> list[list[bool]]:
    m = re.search(rf"{name}\[\]\s*=\s*\{{(.*?)\}};", header, re.S)
    if not m:
        sys.exit(f"ERROR: {name} not found in {HOME96}")
    vals = [int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]{2}", m.group(1))]
    row_bytes = size // 8
    if len(vals) != size * row_bytes:
        sys.exit(f"ERROR: {name} has {len(vals)} bytes, expected {size * row_bytes}")
    return [
        [(vals[r * row_bytes + (c >> 3)] >> (7 - (c & 7))) & 1 == 0 for c in range(size)]
        for r in range(size)
    ]


def storage_to_screen(grid: list[list[bool]], size: int) -> list[list[bool]]:
    # storage(row, col) -> screen x = size-1-row, y = col
    return [[grid[size - 1 - x][y] for y in range(size)] for x in range(size)]


def screen_to_storage(screen: list[list[bool]], size: int) -> list[list[bool]]:
    # inverse: screen x,y -> storage row = size-1-x, col = y
    return [[screen[size - 1 - row][col] for col in range(size)] for row in range(size)]


def glyph_y_extent(screen: list[list[bool]], size: int) -> tuple[int, int]:
    ys = [y for y in range(size) if any(screen[x][y] for x in range(size))]
    return min(ys), max(ys)


def vstretch_box(screen: list[list[bool]], size: int, target_h: int) -> list[list[bool]]:
    y0, y1 = glyph_y_extent(screen, size)
    h0 = y1 - y0 + 1
    if target_h <= h0:
        sys.exit(f"ERROR: target height {target_h} must exceed current {h0}")
    factor = h0 / target_h
    center = (y0 + y1) / 2.0
    ny0 = center - target_h / 2.0  # top of stretched glyph (float)
    ny1 = ny0 + target_h - 1.0
    if ny0 < 0 or ny1 > size - 1:
        sys.exit(f"ERROR: stretched glyph [{ny0:.1f}..{ny1:.1f}] exceeds 0..{size - 1}")

    out = [[False] * size for _ in range(size)]
    for y in range(size):
        if y < ny0 or y > ny1:
            continue  # outside stretched glyph -> blank
        # source y-interval (half-open) covered by this output row
        sy0 = y0 + (y - ny0) * factor
        sy1 = y0 + (y + 1 - ny0) * factor
        lo, hi = max(int(sy0), 0), min(int(sy1) + 1, size)
        for x in range(size):
            num = den = 0.0
            for sy in range(lo, hi):
                w = min(sy + 1, sy1) - max(sy, sy0)
                if w <= 0:
                    continue
                den += w
                if screen[x][sy]:
                    num += w
            out[x][y] = den > 0 and num / den >= 0.5
    return out


def pack_storage(grid: list[list[bool]], size: int) -> list[int]:
    row_bytes = size // 8
    vals = []
    for r in range(size):
        for b in range(row_bytes):
            byte = 0
            for bit in range(8):
                c = b * 8 + bit
                if grid[r][c]:  # ink -> bit 0
                    byte &= ~(0x80 >> bit) & 0xFF
                else:
                    byte |= 0x80 >> bit
            vals.append(byte)
    return vals


def render_c_array(name: str, vals: list[int], per_line: int = 12) -> str:
    lines = []
    for i in range(0, len(vals), per_line):
        chunk = ", ".join(f"0x{v:02X}" for v in vals[i : i + per_line])
        lines.append(f"    {chunk}, ")
    return f"static const uint8_t {name}[] = {{\n" + "\n".join(lines).rstrip(", \n") + "\n};\n"


def main() -> None:
    header = HOME96.read_text()
    storage = parse_storage_grid(header, ICON_NAME, 96)
    screen = storage_to_screen(storage, 96)
    y0, y1 = glyph_y_extent(screen, 96)
    print(f"before: screen glyph y {y0}..{y1} (h={y1 - y0 + 1})")
    stretched = vstretch_box(screen, 96, TARGET_HEIGHT)
    ny0, ny1 = glyph_y_extent(stretched, 96)
    print(f"after : screen glyph y {ny0}..{ny1} (h={ny1 - ny0 + 1})")
    new_vals = pack_storage(screen_to_storage(stretched, 96), 96)

    m = re.search(rf"static const uint8_t {ICON_NAME}\[\] = \{{.*?\}};\n", header, re.S)
    header = header[: m.start()] + render_c_array(ICON_NAME, new_vals) + header[m.end() :]
    HOME96.write_text(header)
    print(f"wrote {HOME96}")


if __name__ == "__main__":
    main()
