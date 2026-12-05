#!/usr/bin/env python3
"""Regenerate the flash-baked CJK UI fallback fonts (notosanssc_ui_14_*).

[2026-11-24 缺字修复] 背景: "我的字体" 等新文案加入后未重新生成烘焙字库, 实测 7 个
UI 文案用字(我/的→的已有,实缺: 停刻官弃我止缺)不在字库里 —— SD 字库未加载时
(从未配置 SD 字体的设备 / 传书页 suppressForUiOnlyPage 期间)这些文案的缺字显示豆腐。
resolveTextFontId 候选①' 是【整串全覆盖】检查, 一个字缺整串就落不进去。

本脚本让字库覆盖【自动跟随文案】, 以后新增中文文案后重跑本脚本即可, 不再手工补区间:
  1. 解析现有 notosanssc_ui_14_{regular,bold}.h 头部 "Command used:" 的
     --additional-intervals (只增不减, 保证不丢任何已有字形);
  2. 并入 lib/I18n/translations/chinese.yaml 的全部 CJK 字符;
  3. fonttools instancer 把可变字体实例化为 w500(regular)/w700(bold) ——
     与原始手工生成命令的实例化字重一致(头文件注释可考证);
  4. 调 fontconvert.py 重新生成两个头文件(name/size/--no-default-intervals/--2bit
     与原命令一致, 保证符号名 notosanssc_ui_14_w400/w700 不变, 引用不断);
  5. 自验: 重新解析生成结果, 断言 yaml 全字符覆盖, 缺字即报错退出。

用法:
  python3 build-cjk-ui-font.py            # 需要 requirements.txt 的依赖(fonttools/freetype-py)
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
BUILTIN = os.path.normpath(os.path.join(HERE, "..", "builtinFonts"))
ROOT = os.path.normpath(os.path.join(HERE, "..", "..", ".."))
TRANSLATIONS = os.path.join(ROOT, "lib", "I18n", "translations", "chinese.yaml")
VARIABLE_FONT = os.path.join(ROOT, ".cache", "cjk-fonts", "NotoSansSC%5Bwght%5D.ttf")

TARGETS = [
    # (输出头文件, fontconvert name 参数, 实例化字重) —— name 必须与现有头文件的
    # 导出符号(notosanssc_ui_14_w400/w700)一致, 否则引用方编译失败。
    ("notosanssc_ui_14_regular.h", "notosanssc_ui_14_w400", 500),
    ("notosanssc_ui_14_bold.h", "notosanssc_ui_14_w700", 700),
]


def parse_existing_intervals(header_path):
    """从头文件头部 'Command used:' 注释里解析原始 --additional-intervals 列表。"""
    with open(header_path, "r", encoding="utf-8") as f:
        head = f.read(64 * 1024)
    m = re.search(r"Command used:(.*)", head, re.S)
    if not m:
        raise SystemExit(f"ERROR: {header_path} 里找不到 'Command used:' 注释")
    pairs = re.findall(r"--additional-intervals (0x[0-9A-Fa-f]+),(0x[0-9A-Fa-f]+)", m.group(1))
    return [(int(a, 16), int(b, 16)) for a, b in pairs]


def yaml_cjk_codepoints(yaml_path):
    """提取文案里的全部 CJK 统一表意字符(含扩展A/兼容区)与中文标点。"""
    with open(yaml_path, "r", encoding="utf-8") as f:
        text = f.read()
    cps = set()
    for ch in text:
        cp = ord(ch)
        if 0x3400 <= cp <= 0x4DBF or 0x4E00 <= cp <= 0x9FFF or 0xF900 <= cp <= 0xFAFF:
            cps.add(cp)
    return cps


def merge_intervals(pairs):
    """排序 + 合并重叠/相邻区间, 输出 fontconvert 的 --additional-intervals 参数。"""
    pairs = sorted(set(pairs))
    merged = []
    for a, b in pairs:
        if merged and a <= merged[-1][1] + 1:
            merged[-1][1] = max(merged[-1][1], b)
        else:
            merged.append([a, b])
    return merged


def instantiate_variable_font(weight, out_path):
    """fonttools instancer: 可变字体 -> 指定 wght 的静态实例。"""
    from fontTools import varLib
    from fontTools.varLib.instancer import instantiateVariableFont
    from fontTools.ttLib import TTFont

    font = TTFont(VARIABLE_FONT)
    instantiateVariableFont(font, {"wght": weight}, inplace=True)
    font.save(out_path)


def coverage_check(header_path, required_cps):
    """生成后自验: 头文件注释里的区间必须覆盖 required_cps 全部码点。"""
    have = parse_existing_intervals(header_path)

    def covered(cp):
        return any(a <= cp <= b for a, b in have)

    missing = sorted(cp for cp in required_cps if not covered(cp))
    if missing:
        raise SystemExit(
            "ERROR: " + header_path + " 生成后仍缺字: "
            + " ".join(f"U+{c:04X}({chr(c)})" for c in missing))
    print(f"  OK: {os.path.basename(header_path)} 覆盖全部 {len(required_cps)} 个文案字符")


def main():
    if not os.path.exists(VARIABLE_FONT):
        raise SystemExit(f"ERROR: 找不到可变字体源 {VARIABLE_FONT}")
    if not os.path.exists(TRANSLATIONS):
        raise SystemExit(f"ERROR: 找不到文案 {TRANSLATIONS}")

    required = yaml_cjk_codepoints(TRANSLATIONS)
    print(f"chinese.yaml CJK 字符: {len(required)} 个")

    for header_name, name_arg, weight in TARGETS:
        header_path = os.path.join(BUILTIN, header_name)
        existing = parse_existing_intervals(header_path)
        print(f"\n== {header_name}: 原区间 {len(existing)} 段 ==")

        # 只增不减: 原区间 ∪ 文案字符
        pairs = list(existing) + [(cp, cp) for cp in required]
        merged = merge_intervals(pairs)
        args = []
        for a, b in merged:
            args += ["--additional-intervals", f"0x{a:X},0x{b:X}"]

        with tempfile.TemporaryDirectory() as tmp:
            static_ttf = os.path.join(tmp, f"NotoSansSC_w{weight}.ttf")
            instantiate_variable_font(weight, static_ttf)
            out = subprocess.run(
                [sys.executable, os.path.join(HERE, "fontconvert.py"), name_arg, "14",
                 static_ttf, *args, "--no-default-intervals", "--2bit"],
                capture_output=True, text=True)
            if out.returncode != 0:
                raise SystemExit(f"ERROR: fontconvert.py 失败:\n{out.stderr[-2000:]}")
            with open(header_path, "w", encoding="utf-8") as f:
                f.write(out.stdout)
            print(f"  生成 {header_path} ({len(out.stdout)//1024} KB)")

        coverage_check(header_path, required)

    print("\n全部完成。重编译固件后生效(未自动编译)。")


if __name__ == "__main__":
    main()
