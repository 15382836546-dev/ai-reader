#!/usr/bin/env python3
"""
【作用】把 PNG 图片转成 e-ink 1bpp 位图 C 头文件(static const uint8_t[]),
        供 ESP32 固件直接编进 flash(.rodata) 使用, 不占 DRAM 运行时堆。

【背景】e39p1 面板 768x552 物理分辨率, 但 GfxRenderer 在 Portrait 逻辑视口下
        getScreenWidth()=panelHeight=552、getScreenHeight()=panelWidth=768,
        所以"竖屏满屏壁纸"必须是 552x768。

【编码约定】(与既有 src/images/Logo120.h 一致)
        - 1bpp, MSB-first: 每个字节的 bit7 = 该行最左边的像素
        - bit 0 = 有墨(黑), bit 1 = 白(无墨)
        - 行主序: row_bytes = ceil(width/8), 总字节 = row_bytes * height

【阈值 THRESHOLD 怎么选】灰度 < THRESHOLD 判为墨点(黑), >= 判为白。
        - 太低(如 128): 设计稿里的"浅灰字"会被判成白色而消失
        - 太高(如 240): 白底的轻微噪点/渐变会被判成黑, 白底发脏
        - 经验: 用 --hist 先跑灰度直方图, 找到"浅色内容"与"白底"之间的空档, 阈值取空档处
        - 本项目 defaultcover.png: 深色字 0-63(19%), 浅灰字 128-191(6.7%), 白底 240-255(71.5%)
          → 阈值 180 落在浅字(<=191)与白底(>=240)之间, 浅字保留且白底干净

【用法】
        python3 gen_eink_bitmap.py <input.png> <output.h> [数组名] [阈值]
        python3 gen_eink_bitmap.py --hist <input.png>          # 只看灰度直方图, 帮助选阈值

【示例】
        python3 gen_eink_bitmap.py ~/Desktop/defaultcover.png \
            /path/to/src/images/DefaultPowerOffCover.h DefaultPowerOffCover 180
"""

import sys
import os
import re
import argparse


def load_gray(path):
    """【作用】读 PNG 并转灰度; 返回 (PIL 灰度图, 宽, 高)。"""
    from PIL import Image
    im = Image.open(path)
    if im.mode != 'L':
        im = im.convert('L')
    return im, im.size[0], im.size[1]


def print_histogram(im):
    """【作用】打印 16 级灰度直方图 + 关键区间占比, 用于挑选二值化阈值。"""
    w, h = im.size
    px = im.load()
    tot = w * h
    hist = [0] * 16
    for y in range(h):
        for x in range(w):
            hist[px[x, y] // 16] += 1
    print(f'=== 灰度直方图 ({w}x{h}, 0=纯黑 ... 255=纯白) ===')
    for i, c in enumerate(hist):
        if c == 0:
            continue
        bar = '#' * max(1, int(c * 50 / tot))
        print(f'  {i*16:3d}-{i*16+15:3d}: {c*100/tot:5.1f}%  {bar}')

    def cnt(lo, hi):
        n = 0
        for y in range(h):
            for x in range(w):
                if lo <= px[x, y] <= hi:
                    n += 1
        return n

    print()
    print('=== 关键区间(用于选阈值) ===')
    for lo, hi, note in [
        (0, 63, '纯黑(深色内容)'),
        (64, 127, '深灰(过渡/反锯齿)'),
        (128, 191, '浅灰(浅色字常落这里)'),
        (192, 239, '更浅(极淡装饰/白底渐变)'),
        (240, 255, '近白(白底, 应保持白)'),
    ]:
        print(f'  {lo:3d}-{hi:3d}: {cnt(lo,hi)*100/tot:5.2f}%   {note}')
    print()
    print('提示: 阈值取"浅色内容区间上界"与"白底下界"之间的空档值。')


def encode_1bpp(im, threshold):
    """【作用】按阈值把灰度图编码成 1bpp MSB-first 字节数组(bit0=有墨)。
    【入参】im=PIL 灰度图; threshold=二值化阈值(<threshold 判为墨点)。
    【返回值】bytearray, 长度 = ceil(w/8) * h。"""
    w, h = im.size
    px = im.load()
    row_bytes = (w + 7) // 8
    buf = bytearray(row_bytes * h)
    for y in range(h):
        base = y * row_bytes
        for x in range(w):
            if px[x, y] >= threshold:
                # 白/无墨 -> 置 1 (bit0=有墨, 故白=1)
                buf[base + (x >> 3)] |= (1 << (7 - (x & 7)))
            # 墨点保持 0, 不需要操作
    return buf


def write_header(path, name, buf, w, h, src_name, threshold):
    """【作用】把字节数组写成 C 头文件。"""
    row_bytes = (w + 7) // 8
    lines = [
        '#pragma once',
        '#include <cstdint>',
        '',
        f'// Image dimensions: {w}x{h} (Portrait logical viewport; matches renderer.getScreenWidth/Height())',
        f'// Source: {src_name}',
        f'// Binarized at grayscale threshold < {threshold} = ink (see scripts/gen_eink_bitmap.py)',
        f'// Format: 1-bit, MSB first, bit==0 = black ink, row-major ({w} pixels/row = {row_bytes} bytes/row x {h} rows = {len(buf)} bytes).',
        f'static const uint8_t {name}[{len(buf)}] = {{',
    ]
    for i in range(0, len(buf), 16):
        chunk = buf[i:i + 16]
        lines.append('    ' + ', '.join(f'0x{b:02x}' for b in chunk) + ',')
    lines += ['};', '']
    with open(path, 'w') as f:
        f.write('\n'.join(lines))


def decode_preview(h_path, out_png):
    """【作用】反向解码 C 头文件回 PNG, 用于肉眼核对固件里实际存的内容。
    【返回值】(墨点数, 总像素数, 宽, 高)。"""
    from PIL import Image
    txt = open(h_path).read()
    m = re.search(r'\w+\[(\d+)\]\s*=\s*\{(.*?)\};', txt, re.S)
    if not m:
        raise SystemExit('未能从头文件解析数组')
    n = int(m.group(1))
    vals = [int(x, 16) for x in re.findall(r'0x([0-9a-fA-F]{2})', m.group(2))]
    if len(vals) != n:
        raise SystemExit(f'字节数不符: 声明 {n}, 解析 {len(vals)}')
    # 尺寸从头注释里还原
    dm = re.search(r'Image dimensions:\s*(\d+)x(\d+)', txt)
    w, h = (int(dm.group(1)), int(dm.group(2))) if dm else (552, 768)
    row_bytes = (w + 7) // 8
    if len(vals) != row_bytes * h:
        raise SystemExit(f'尺寸与字节数不匹配: {w}x{h} 应为 {row_bytes*h}, 实际 {len(vals)}')
    img = Image.new('1', (w, h))
    tp = img.load()
    ink = 0
    for y in range(h):
        for x in range(w):
            bit = (vals[y * row_bytes + (x >> 3)] >> (7 - (x & 7))) & 1
            is_ink = (bit == 0)
            if is_ink:
                ink += 1
            tp[x, y] = 0 if is_ink else 1
    img.save(out_png)
    return ink, w * h, w, h


def main():
    ap = argparse.ArgumentParser(description='PNG -> e-ink 1bpp C bitmap header')
    ap.add_argument('input', help='输入 PNG')
    ap.add_argument('output', nargs='?', help='输出 .h 路径')
    ap.add_argument('name', nargs='?', default='Bitmap', help='C 数组名')
    ap.add_argument('threshold', nargs='?', type=int, default=180, help='二值化阈值 (默认 180)')
    ap.add_argument('--hist', action='store_true', help='只打印灰度直方图(用于选阈值), 不生成文件')
    ap.add_argument('--preview', help='额外导出解码核对图到该 PNG 路径')
    args = ap.parse_args()

    im, w, h = load_gray(args.input)
    print(f'输入: {args.input}  size={w}x{h}')

    if args.hist:
        print_histogram(im)
        return

    if not args.output:
        ap.error('生成模式需要 <output.h> 参数')

    buf = encode_1bpp(im, args.threshold)
    ink = sum(1 for y in range(h) for x in range(w)
              if not (buf[y * ((w + 7) // 8) + (x >> 3)] >> (7 - (x & 7))) & 1)
    write_header(args.output, args.name, buf, w, h, os.path.basename(args.input), args.threshold)
    print(f'输出: {args.output}  {os.path.getsize(args.output)} 字节')
    print(f'位图: {w}x{h} = {(w+7)//8} 字节/行 x {h} 行 = {len(buf)} 字节')
    print(f'墨点: {ink} / {w*h} = {ink*100//(w*h)}%  (阈值 {args.threshold})')

    if args.preview:
        n, tot, pw, ph = decode_preview(args.output, args.preview)
        print(f'核对图: {args.preview}  墨点 {n}/{tot} = {n*100//tot}%')
        assert n == ink, '解码墨点数与编码不一致, 编码有 bug!'


if __name__ == '__main__':
    main()
