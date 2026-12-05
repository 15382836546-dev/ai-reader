#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
make_test_cpfont.py — 生成一个 .cpfont(v4) 文件。

【重要：本脚本现在是官方转换管线的薄封装, 不再自带渲染器】

历史教训(2026-11-24): 早期版本用 Pillow 自己渲染字形, 与设备/官方口径有三处
偏差, 导致真机表现为"选字体后字很小、样式和 TTF 不一样、体积只有官方一半":
  1. 字号单位: Pillow 按 px 渲染, 设备约定是 pt@150DPI(1pt = 2.083px)。
  2. 像素格式: 自研 1-bit(8 像素/字节, 50% 阈值) → 细笔画被吃掉。
     官方是 **2-bit**(4 像素/字节, 25% 阈值, 4 级灰阶), 设备 BW 模式下
     raw>=1 即画黑, 细笔画保得住。
  3. 位图口径: Pillow 的 getbbox 宽度 = advance(含右侧空白),
     官方是 FreeType 的 **紧致墨迹 bbox**(bitmap.width/rows) +
     bitmap_left/bitmap_top 定位。

所以现在统一走官方脚本 lib/EpdFont/scripts/fontconvert_sdcard.py:
  - face.set_char_size(pt<<6, pt<<6, 150, 150)  → 1pt = 2.083px
  - FreeType FT_LOAD_RENDER, 位图=紧致墨迹 bbox
  - 4-bit 灰度 → 2-bit 量化(≥12→3黑 / ≥8→2深灰 / ≥4→1浅灰)
  - advance = 12.4 定点, left/top = bitmap_left/bitmap_top
  - advanceY/ascender/descender = FreeType face.size(按 '|' 字形加载后取值)
产出与设备内置字库、官方 SD 字库(如 LXGWWenKai.font)逐字节同口径。

用法:
  python3 tools/make_test_cpfont.py --out out.cpfont --cjk-font a.ttf --size 14
  python3 tools/make_test_cpfont.py --out out.cpfont --cjk-font a.ttf --sizes 12,14,16,18
  python3 tools/make_test_cpfont.py --out out.cpfont --cjk-font a.ttf --size 14 \
      --intervals latin-ext,cjk
  python3 tools/make_test_cpfont.py --out out.cpfont --cjk-font a.ttf --size 14 \
      --chars-file chars.txt            # 自定义字符集(自动并成区间)
"""

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
OFFICIAL_CONVERTER = REPO_ROOT / "lib" / "EpdFont" / "scripts" / "fontconvert_sdcard.py"

DEFAULT_INTERVALS = "latin-ext,cjk"


def chars_to_intervals(chars_file: Path, max_gap: int = 2) -> str:
    """把字符文件里的码位并成区间串(官方支持 (0xSTART-0xEND) 语法)。

    max_gap 合并空洞, 与官方 _build_cjk_core_intervals 同思路:
    相邻码位空洞 <= max_gap 时合并, 避免区间数超设备 MAX_INTERVALS(4096)。
    """
    text = chars_file.read_text(encoding="utf-8", errors="ignore")
    cps = sorted({ord(c) for c in text})
    if not cps:
        sys.exit(f"错误: 字符文件 {chars_file} 里没有字符")
    merged = []
    start = prev = cps[0]
    for cp in cps[1:]:
        if cp - prev - 1 <= max_gap:
            prev = cp
        else:
            merged.append((start, prev))
            start = prev = cp
    merged.append((start, prev))
    return ",".join(f"(0x{a:X}-0x{b:X})" for a, b in merged)


def main() -> int:
    ap = argparse.ArgumentParser(description="生成 .cpfont(v4)(官方口径, 走 fontconvert_sdcard.py)")
    ap.add_argument("--out", required=True, help="输出 .cpfont 路径")
    ap.add_argument("--size", type=int, help="单个字号(pt)")
    ap.add_argument("--sizes", help="多个字号, 逗号分隔(如 12,14,16,18)")
    ap.add_argument("--cjk-font", default="", help="源字体文件(TTF/OTF)")
    ap.add_argument("--latin-font", default="", help="回退字体(缺字时使用)")
    ap.add_argument("--style", default="regular",
                    choices=["regular", "bold", "italic", "bolditalic"], help="字形风格")
    ap.add_argument("--intervals", default=DEFAULT_INTERVALS,
                    help=f"字符集区间预设(默认 {DEFAULT_INTERVALS}, 与官方 LXGWWenKai.font 同口径)")
    ap.add_argument("--chars-file", default="", help="自定义字符集文件(与 --intervals 二选一)")
    ap.add_argument("--name", default="", help="输出文件名主干(默认取 --out 的文件名主干)")
    args = ap.parse_args()

    if not args.cjk_font:
        sys.exit("错误: 必须指定 --cjk-font <源字体>")
    if not args.size and not args.sizes:
        sys.exit("错误: 必须指定 --size 或 --sizes")
    if not OFFICIAL_CONVERTER.exists():
        sys.exit(f"错误: 找不到官方转换脚本 {OFFICIAL_CONVERTER}")

    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    family = args.name or out.stem.split("_")[0]

    intervals = args.intervals
    if args.chars_file:
        intervals = chars_to_intervals(Path(args.chars_file))

    sizes = args.sizes if args.sizes else str(args.size)
    with tempfile.TemporaryDirectory(prefix="cpfont_") as tmp:
        cmd = [
            sys.executable, str(OFFICIAL_CONVERTER), args.cjk_font,
            "--intervals", intervals,
            "--sizes", sizes,
            "--style", args.style,
            "--name", family,
            "--output-dir", tmp,
        ]
        if args.latin_font:
            cmd += ["--fallback-regular", args.latin_font]
        proc = subprocess.run(cmd, text=True, capture_output=True)
        sys.stderr.write(proc.stderr)
        if proc.returncode != 0:
            sys.stderr.write(proc.stdout)
            sys.exit(f"错误: 官方转换脚本执行失败 (exit {proc.returncode})")

        produced = sorted(Path(tmp).glob("*.cpfont"))
        if not produced:
            sys.exit("错误: 官方脚本没有产出 .cpfont")
        # 单字号 → 直接落到 --out; 多字号 → 逐个落到 <out 所在目录>/<Family>_<size>.cpfont
        if len(produced) == 1:
            out.write_bytes(produced[0].read_bytes())
            print(f"已生成: {out}  ({out.stat().st_size} 字节)")
        else:
            for p in produced:
                dst = out.parent / p.name
                dst.write_bytes(p.read_bytes())
                print(f"已生成: {dst}  ({dst.stat().st_size} 字节)")

    print(f"  区间预设: {intervals[:80]}{'...' if len(intervals) > 80 else ''}")
    print(f"  字号: {sizes}  像素格式: 2-bit 灰阶(官方口径)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
