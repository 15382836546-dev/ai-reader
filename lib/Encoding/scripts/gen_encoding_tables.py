#!/usr/bin/env python3
"""
【作用】生成 GBK / Shift-JIS -> Unicode 的映射表, 供 lib/Encoding 在设备端把
        中文 TXT(GBK/GB2312) 与日文 TXT(Shift-JIS) 解码成 UTF-8 后交给排版层。
        固件本身不内置这张表(体积太大且是纯数据), 由本脚本产出 EncodingTables.cpp。

【用法】python3 lib/Encoding/scripts/gen_encoding_tables.py
        产出: lib/Encoding/EncodingTables.cpp

【表结构】扁平 uint16 三元组流: [first, last, uniStart, first, last, uniStart, ...]
        - first/last: 双字节内码(高字节 << 8 | 低字节), 闭区间
        - uniStart  : first 对应的 Unicode 码位
        - 段内保证 (code - first) 与 (unicode - uniStart) 同步递增, 故解码时
          uni = uniStart + (code - first), 一次二分即可命中, 无需逐码位存储。
        - 之所以按"内码连续 + Unicode 连续"双条件切段, 是因为 GBK 汉字区按拼音
          排列、Unicode 按部首排列, 两者不同步 —— 单靠内码连续无法线性映射。

【入参】无(命令行无参数)
【返回值】进程退出码 0 表示生成成功; 非 0 表示写文件失败。
"""

import os
import sys

OUT_NAME = "EncodingTables.cpp"


def collect_pairs(codec, lead_range, trail_range):
    """
    【作用】枚举某个双字节编码的全部有效 (内码, Unicode) 对。
    【入参】codec: Python 编解码器名('gbk' / 'shift_jis')
            lead_range : range, 首字节取值域
            trail_range: range, 次字节取值域
    【返回值】list[tuple[int, int]], 按内码升序
    """
    pairs = []
    for hi in lead_range:
        for lo in trail_range:
            raw = bytes((hi, lo))
            try:
                ch = raw.decode(codec)
            except UnicodeDecodeError:
                continue  # 该内码在此编码下未定义
            if len(ch) != 1:
                continue  # 代理项/组合序列, 设备端用不到
            pairs.append(((hi << 8) | lo, ord(ch)))
    return pairs


def build_runs(pairs):
    """
    【作用】把 (内码, Unicode) 对压成"双连续"段: 内码递增 1 且 Unicode 也递增 1
            的相邻对合并成一段。
    【入参】pairs: 升序的 (内码, Unicode) 列表
    【返回值】list[tuple[first, last, uniStart]]
    """
    runs = []
    first = prev_code = uni_start = prev_uni = None
    for code, uni in pairs:
        if first is not None and code == prev_code + 1 and uni == prev_uni + 1:
            pass  # 继续保持当前段
        else:
            if first is not None:
                runs.append((first, prev_code, uni_start))
            first, uni_start = code, uni
        prev_code, prev_uni = code, uni
    if first is not None:
        runs.append((first, prev_code, uni_start))
    return runs


def emit(f, symbol, runs):
    """【作用】把一个段表写成 C 的 uint16 扁平数组。"""
    f.write(f"const uint16_t {symbol}[] = {{\n")
    line = []
    for first, last, uni in runs:
        line.append(f"0x{first:04X},0x{last:04X},0x{uni:04X},")
        if len(line) == 6:  # 每行两段, 保持可读性
            f.write("    " + " ".join(line) + "\n")
            line = []
    if line:
        f.write("    " + " ".join(line) + "\n")
    f.write("};\n")
    f.write(f"const uint32_t {symbol}Count = {len(runs)};\n\n")


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    out_path = os.path.join(here, "..", OUT_NAME)

    # GBK: 首字节 0x81-0xFE, 次字节 0x40-0xFE(跳过 0x7F)。Python 的 'gbk'
    # 已含 GB2312 全字集与 GBK 扩展, 覆盖简体中文 TXT 的绝大多数场景。
    gbk_runs = build_runs(collect_pairs("gbk", range(0x81, 0xFF), range(0x40, 0xFF)))

    # Shift-JIS: 首字节 0x81-0x9F / 0xE0-0xEF, 次字节 0x40-0xFC。单字节半角
    # 片假名(0xA1-0xDF)是线性映射 U+FF61 + n, 在 C++ 侧直接算, 不进表。
    sjis_pairs = []
    for lead_range in (range(0x81, 0xA0), range(0xE0, 0xF0)):
        sjis_pairs.extend(collect_pairs("shift_jis", lead_range, range(0x40, 0xFD)))
    sjis_pairs.sort()
    sjis_runs = build_runs(sjis_pairs)

    with open(out_path, "w", encoding="utf-8") as f:
        f.write("// 本文件由 lib/Encoding/scripts/gen_encoding_tables.py 自动生成, 请勿手改。\n")
        f.write("// GBK / Shift-JIS -> Unicode 段表, 结构见 Encoding.h 的 MappingRun 说明。\n\n")
        f.write('#include "Encoding.h"\n\n')
        f.write("namespace encoding {\n\n")
        emit(f, "kGbkRuns", gbk_runs)
        emit(f, "kSjisRuns", sjis_runs)
        f.write("}  // namespace encoding\n")

    total = (len(gbk_runs) + len(sjis_runs)) * 6
    print(f"{OUT_NAME}: GBK {len(gbk_runs)} runs, Shift-JIS {len(sjis_runs)} runs, "
          f"~{total / 1024:.0f} KB rodata")
    return 0


if __name__ == "__main__":
    sys.exit(main())
