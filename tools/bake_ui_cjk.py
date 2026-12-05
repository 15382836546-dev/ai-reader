#!/usr/bin/env python3
"""
Bake flash-resident CJK UI fonts from chinese.yaml + japanese.yaml character set.

Purpose
-------
Pre-generate small builtin .h files containing only the CJK characters actually
used in the firmware UI strings. These fonts are compiled into the firmware's
flash (rodata) so:

  * The UI (menus/settings/dialogs) can render Chinese/Japanese even when no
    SD card is inserted.
  * Book bodies still go through the full SD-card cjk-core subset (much larger).

Inputs
------
  * lib/I18n/translations/chinese.yaml
  * lib/I18n/translations/japanese.yaml
  * NotoSansSC[wght].ttf + NotoSansJP[wght].ttf (variable fonts from Google Fonts)

Outputs
-------
  * lib/EpdFont/builtinFonts/notosanssc_ui_14_regular.h
  * lib/EpdFont/builtinFonts/notosanssc_ui_14_bold.h
  * lib/EpdFont/builtinFonts/notosansjp_ui_14_regular.h
  * lib/EpdFont/builtinFonts/notosansjp_ui_14_bold.h

These match the EpdFontFamily format produced by lib/EpdFont/scripts/fontconvert.py
(2-bit greyscale mode, 14 pt only — same pixel format as the SD-card CJK fonts so the
device renders both through the same 4-level-grey + dither path). No 16 pt files: the
flash CJK font is a fallback registered against every non-CJK UI size, so all CJK runs
render at a fixed 14 pt.

Prerequisites
-------------
  pip install -r lib/EpdFont/scripts/requirements.txt  (fonttools, freetype-py)

Usage
-----
  1) Download source TTFs once (Google Fonts, variable, OFL):
     curl -L -o NotoSansSC.ttf \\
       "https://raw.githubusercontent.com/google/fonts/main/ofl/notosanssc/NotoSansSC%5Bwght%5D.ttf"
     curl -L -o NotoSansJP.ttf \\
       "https://raw.githubusercontent.com/google/fonts/main/ofl/notosansjp/NotoSansJP%5Bwght%5D.ttf"

  2) Run this script from the repo root:
     python3 tools/bake_ui_cjk.py

    3) Wire into firmware (main.cpp): keep the insertFont() block guarded by
     `#ifdef CROSSPOINT_CJK_FLASH_FONT`. Total flash cost: ~150-200 KB rodata
     (4 files × ~14-50 KB each; the .h *source* is larger because each bitmap
     byte is printed as `0xXX,` text, but the compiler emits only the raw bytes).

Notes
-----
  * [2026-09-11] BOTH fonts are baked from the UNION of chinese.yaml + japanese.yaml
    codepoints, each preferring its own face's glyph shapes. The device language is
    switchable at runtime (no reboot) while the flash fallback font is picked at boot
    from SETTINGS.language, so a per-language charset leaves the other language's UI
    with missing glyphs (blank rows / replacement diamonds) after a language switch.
    See the comment in `main()` for the full failure chain.
  * Run this after editing chinese.yaml / japanese.yaml: the baked char set is a
    snapshot of those files, so a string added later is missing from the font until
    re-baked (e.g. STR_PIN_DIGIT_OF's 桁 was absent from an older bake).
  * [2026-11-30 需求] 烘焙集扩容: yaml 字符 ∪ 通用规范汉字表一级 3500 字(tools/gsc_level1_3500.txt)
    ∪ 完整 ASCII ∪ Latin-1 音符字母 ∪ 中西文标点 —— 动态书名(传书页/云端下载页)豆腐的根治点。
    [2026-11-30 实测] 3700 字双权重 rodata ≈ 1394KB(比原 204KB +1.19MB), bin 预估 ~7.0MB,
    OTA 槽余量 ~0.75MB —— 单字实测 ~193B/权重, 高于早期 134B 估算(旧均值被便宜的字形拉低)。
  * Variable fonts are instanced to 500 (regular, Medium — chosen for e-ink
    stroke darkness) and 700 (bold) before baking because freetype-py cannot
    read variable axes directly. [2026-10-19] The instancing call was silently
    a no-op until today (instantiateVariableFont returns a new font; the old
    code saved the untouched variable font), so every past bake actually
    rendered the wght=100 Thin default master — the real root cause of "CJK
    text looks pale next to Latin". Symbol names stay ..._w400/..._w700 to
    match the firmware's expected EpdFontData symbols.
  * Output files overwrite the same names without warning — keep .h files in
    git so reviewer sees the diff (it's data, not code).
"""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

import yaml

REPO_ROOT = Path(__file__).resolve().parent.parent
FONT_DIR = REPO_ROOT / "lib" / "EpdFont" / "builtinFonts"
SCRIPTS_DIR = REPO_ROOT / "lib" / "EpdFont" / "scripts"
ZH_YAML = REPO_ROOT / "lib" / "I18n" / "translations" / "chinese.yaml"
JP_YAML = REPO_ROOT / "lib" / "I18n" / "translations" / "japanese.yaml"
# [2026-11-30 需求] 扩容: 内置 CJK 回退字库从"仅 UI 文案字符(778)"扩到 通用规范汉字表一级 3500 字。
#   背景: 传书页/云端下载页禁用 SD 字库后, 动态书名走本烘焙字库, 778 字集外的字显示豆腐。
#   3500 常用字覆盖现代汉语文本 ~99.5%; 成本 ~269 B/字(双权重 14pt 2-bit), 扩容后
#   rodata ≈ 204KB -> ~950KB, 固件 bin 6.12MB -> ~6.85MB, OTA 槽(7.75MB)余量仍 ~1.2MB。
#   字表来源: txwdzxq/common-standard-chinese-characters-table 与
#   ben-hua/general_standard_chinese 两份独立仓库比对一致后固化入库(见同目录 gsc_level1_3500.txt)。
#   [2026-11-30 实测] 烘焙产物 3700 字双权重 rodata ≈ 1394KB(单字单权重 ~193B, 含 kerning
#   类表 ~2.9KB/权重 与 2505 条区间表), 固件 bin 预估 6.12MB -> ~7.0MB, OTA 槽余量 ~0.75MB。
GSC_LEVEL1_TXT = REPO_ROOT / "tools" / "gsc_level1_3500.txt"

# UI sizes for CJK: only 14 pt. The flash CJK font is a *fallback* — it is
# registered against every non-CJK UI font id (SMALL/UI_10/UI_12/UI_14/UI_16/
# NOTOSANS_*/NOTOSERIF_*) and renders CJK runs at a fixed 14 pt regardless of the
# base size. Baking 16 pt too would double flash with zero benefit because no
# font id routes its fallback to a 16 pt CJK face (verified in setupDisplayAndFonts).
SIZES = (14,)

# Variable font URLs (Google Fonts OFL).
TTF_URLS = {
    "SC": "https://raw.githubusercontent.com/google/fonts/main/ofl/notosanssc/NotoSansSC%5Bwght%5D.ttf",
    "JP": "https://raw.githubusercontent.com/google/fonts/main/ofl/notosansjp/NotoSansJP%5Bwght%5D.ttf",
}


def extract_chars(yaml_path: Path) -> list[int]:
    """Return sorted unique codepoints from all STR_* values in a yaml file."""
    if not yaml_path.exists():
        sys.exit(f"missing {yaml_path}")
    with yaml_path.open() as f:
        data = yaml.safe_load(f)
    chars = set()
    for key, value in data.items():
        if not key.startswith("STR_"):
            continue
        if not isinstance(value, str):
            continue
        for ch in value:
            chars.add(ord(ch))
    return sorted(chars)


def language_name_chars(yaml_path: Path) -> set[int]:
    """Return codepoints of the native language name stored under `_language_name`.

    This key is NOT a STR_* key, but the language-selection list renders it and it
    must be baked into the font — otherwise the list item shows tofu (this was the
    original "language list has no Chinese/Japanese" bug: 简/日本語 were skipped).
    """
    if not yaml_path.exists():
        return set()
    with yaml_path.open() as f:
        data = yaml.safe_load(f)
    v = data.get("_language_name")
    return set(ord(c) for c in v) if isinstance(v, str) else set()


def intervals_from_codepoints(cps: list[int]) -> list[tuple[int, int]]:
    """Merge consecutive codepoints into [start, end] intervals for fontconvert."""
    if not cps:
        return []
    out = []
    st = pv = cps[0]
    for c in cps[1:]:
        if c == pv + 1:
            pv = c
        else:
            out.append((st, pv))
            st = pv = c
    out.append((st, pv))
    return out


def gsc_level1_chars(txt_path: Path) -> set[int]:
    """[2026-11-30 需求] 读通用规范汉字表一级字表(3500), 一行一字, 允许 '#' 注释行与空行。"""
    if not txt_path.exists():
        sys.exit(f"missing {txt_path}")
    chars = set()
    for line in txt_path.open(encoding="utf-8"):
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        if len(s) != 1:
            sys.exit(f"{txt_path}: 每行应恰好一个字, 异常行: {s!r}")
        chars.add(ord(s))
    return chars


def extra_coverage_chars() -> set[int]:
    """[2026-11-30 需求] 顺手补齐烘焙字库的非 CJK 覆盖缺口(混合书名整串会被 CJK 重路由
    到本字库, 之前 ASCII 是从 UI 文案'顺便'收的, 缺 H/Q/Z/#/$/+/@ 等, 混排书名必豆腐):
      • 完整可打印 ASCII 0x20-0x7E(95 字, ~13KB/双权重, 几乎免费);
      • Latin-1 带音符字母(0xC0-0xD6,0xD8-0xF6,0xF8-0xFF, é/ë/ü 等, 修欧洲语言书名混排 tofu);
      • 中西文标点: 弯引号/省略号/破折号/间隔号/书名号等(与 yaml 已收的 ！（），：？。互补)。
    """
    cps = set(range(0x20, 0x7F))
    cps |= set(range(0xC0, 0xD7)) | set(range(0xD8, 0xF7)) | set(range(0xF8, 0x100))
    cps |= {0x00B7}                       # · 间隔号
    # [2026-11-30 实测修正] U+2017/U+201B/U+201F/U+2023/U+2024 在 Noto Sans SC 中无字形,
    #   烘焙时被 fontconvert 静默丢弃, 请求集与产物集不一致 —— 收窄到字体实际有的码点。
    cps |= set(range(0x2013, 0x2017))     # – — ‒ ―
    # [2026-11-30 实测修正] Noto Sans SC 无 ‛(U+201B)/‟(U+201F) 字形, 弯引号逐个枚举。
    cps |= {0x2018, 0x2019, 0x201A, 0x201C, 0x201D, 0x201E}  # ‘ ’ ‚ “ ” „
    cps |= set(range(0x2020, 0x2023))     # † ‡ •
    cps |= set(range(0x2025, 0x2027))     # ‥ …
    cps |= {0x3001, 0x3002}               # 、 。
    cps |= set(range(0x3008, 0x3012))     # 〈〉《》「」『』【】
    cps |= {0xFF01, 0xFF08, 0xFF09, 0xFF0C, 0xFF1A, 0xFF1B, 0xFF1F}  # ！（），：；？
    return cps


def instance_variable(src_ttf: Path, weight: int, out_dir: Path) -> Path:
    """Use fontTools to instance a variable font at the given weight, return static TTF path."""
    from fontTools.ttLib import TTFont
    from fontTools.varLib import instancer

    font = TTFont(str(src_ttf))
    if "fvar" in font:
        # Instance to fixed weight; drop all other axes' variation.
        # 注: 新版 fontTools(>=4.4) 已移除 TTFont.variation_instance(),
        #     统一走 fontTools.varLib.instancer.instantiateVariableFont。
        # [2026-10-19 必须 inplace=True] instantiateVariableFont 默认 inplace=False、
        #     返回新字体对象; 旧代码把返回值丢掉后 save(font) 存的仍是完整可变字体
        #     (三个权重输出逐字节相同)。freetype 不设 variation 时渲染 fvar 默认主实例
        #     —— NotoSansSC[wght] 的 wght 默认值是 100(Thin)! 所以历代烘焙的
        #     "w400/w700" 实际全是 Thin 细体, 这就是"中文发浅"的真正根因
        #     (设备实测 4 字墨水覆盖 22.6%, 正确实例化后 w400=42.4%)。
        instancer.instantiateVariableFont(font, {"wght": weight}, inplace=True)
    out = out_dir / f"{src_ttf.stem}_w{weight}.ttf"
    font.save(str(out))
    font.close()
    return out


def bake_one(
    family_prefix: str,
    static_ttfs: list[Path],
    intervals: list[tuple[int, int]],
    size: int,
    out_h: Path,
    symbol_suffix: str,
):
    """Invoke fontconvert.py with the static TTF stack + intervals -> .h.

    `static_ttfs` is a list (font stack): the first font is primary, later fonts
    are fallbacks used per-glyph when the primary lacks a codepoint. This lets the
    JP bake borrow simplified-only glyphs (e.g. 简 U+7B80, which Noto Sans JP
    omits) from the SC font while still taking kana from JP.
    """
    # [2026-10-19] 符号名与实际字重解耦: 固件期望的 EpdFontData 符号固定为
    # ..._w400(regular) / ..._w700(bold)(all.h / main.cpp 按此引用), 而 regular
    # 现在实际烘的是 Medium(500) 轮廓 —— 墨水屏上 w400 的横笔画只有 1px 显得"发浅",
    # w500 实测墨水覆盖 48.3% vs Thin 22.6%, 与英文 UI 字体的观感密度对齐。
    name = f"{family_prefix}_{size}_{symbol_suffix}"
    cmd = [
        sys.executable,
        str(SCRIPTS_DIR / "fontconvert.py"),
        name,
        str(size),
    ] + [str(p) for p in static_ttfs]
    for a, b in intervals:
        cmd += ["--additional-intervals", f"0x{a:X},0x{b:X}"]
    cmd += ["--no-default-intervals"]  # CJK fallback: carry only the UI-string glyphs, no Latin/math/arrow set
    # [2026-10-19] 2-bit 灰阶: 与 SD 卡字库(fontconvert_sdcard.py, flags=1 always 2-bit)
    #   的像素格式一致, 设备侧 BW 模式走 GfxRenderer.cpp:507 is2Bit 分支
    #   (覆盖率非 0 即实心黑, 已是设备能画出的最粗结果)。
    #   原生 hinting(不加 --force-autohint): 实测 w500 下与 autohint 覆盖率几乎相同
    #   (48.3% vs 48.0%), 保持与 SD 卡管线一致。
    #   若 2-bit 体积偏大, 可再追加 "--compress"(fontconvert.py 要求 --2bit 才能压缩)。
    cmd += ["--2bit"]
    print(f"  -> {out_h.name} ({len(intervals)} intervals, {sum(b-a+1 for a,b in intervals)} chars)")
    with out_h.open("w", encoding="utf-8") as fout:
        subprocess.run(cmd, check=True, stdout=fout, stderr=sys.stderr)


def main():
    FONT_DIR.mkdir(parents=True, exist_ok=True)

    zh_chars = extract_chars(ZH_YAML)
    # [2026-10-26] 日文已从固件移除(japanese.yaml 移出 + NOTOSANSJP 字库删除):
    #   JP_YAML 缺失时按空集处理, 只烘 SC 一个字体。若要恢复日文,
    #   找回 japanese.yaml 放回 translations/ 再跑本脚本即可。
    jp_chars = extract_chars(JP_YAML) if JP_YAML.exists() else set()
    if not JP_YAML.exists():
        print("japanese.yaml not found -> baking SC only (Japanese was removed 2026-10-26)")
    # Native language names (简体中文 / 日本語) live under `_language_name`, not STR_*.
    # The language-selection list renders EVERY language's name regardless of the
    # active device language, yet the CJK fallback font is chosen per device language
    # (SC or JP). So BOTH fonts must contain BOTH names, or e.g. "日本語" shows tofu
    # when the device language is Chinese/English.
    lang_name_chars = language_name_chars(ZH_YAML)
    if JP_YAML.exists():
        lang_name_chars |= language_name_chars(JP_YAML)
    # [2026-09-11] UNION 烘进两个字体, 而不是各自只烤本语言字符 —— 这是
    # "切换成日语后设置文字都不显示" 的根治点:
    #   设备语言可以在【运行中】切换(设置→语言; LanguageSelectActivity::handleSelection
    #   只写 SETTINGS.language + saveToFile 后立即 onBack, **不重启**), 而 flash 回退
    #   字体是【开机时】由 main.cpp 按 SETTINGS.language 一次性选定的 → 中文开机再切
    #   日语时, 注册的回退仍是 SC 字体, 于是:
    #     ① 串里只要有【一个】码点 SC 字体有(如 "設定" 的 定), GfxRenderer::
    #        resolveTextFontId 就把【整串】改道到 SC 字形 → 其余码点(設)在 SC 字体里
    #        取不到字形 → renderCharImpl 直接 return → 整行只剩零星几个字(截图里的
    #        "定" 就是这个残缺: STR_SETTINGS_TITLE="設定" 丢了 設);
    #     ② 若整串 CJK 码点 SC 字体【全都没有】(如 "フォルダ"), 就不触发改道 → 主
    #        字体画 REPLACEMENT 字形(0xFFFD) → 黑菱形问号(截图里的 "QR ♦♦♦♦")。
    #   两个字体都覆盖 UNION 后, 上述两条路径都不可能再发生; 代价是每个字体多烤
    #   对方语言的字形(SC 539→778, JP 460→778 codepoint, rodata 约 +20KB/字体)。
    # [2026-11-30 需求] 扩容 UNION: 在原 yaml 字符并集基础上, 加入通用规范汉字表一级 3500 字
    #   与补缺覆盖(完整 ASCII / Latin-1 音符字母 / 中西文标点)。这是"动态书名豆腐"的根治点:
    #   传书页/云端下载页禁用 SD 字库后, 书名全走本烘焙字库, 只收 UI 文案字符必然缺字。
    #   代价: 778 -> ~3700 字, rodata ~204KB -> ~950KB(双权重), OTA 槽余量仍 >1MB。
    gsc1 = gsc_level1_chars(GSC_LEVEL1_TXT)
    extra = extra_coverage_chars()
    ui_chars = sorted(set(zh_chars) | set(jp_chars) | lang_name_chars | gsc1 | extra)
    print(f"ZH codepoints: {len(zh_chars)}    JP codepoints: {len(jp_chars)}"
          f"    GSC level-1: {len(gsc1)}    extra coverage: {len(extra)}"
          f"    -> UNION baked into BOTH fonts: {len(ui_chars)}")

    # [2026-12-02] e39p1_jan 恢复日文后的分区烘焙策略:
    #   SC 字体 = 全量 UNION(含 GSC 3500 扩容, 与 2026-11-30 版一致, 只是补回假名等 JP 字符);
    #   JP 字体 = UI 并集子集(zh ∪ jp ∪ 语言名 ∪ 补缺, 不含 GSC 3500)。
    #   原因: 2026-11-30 实测 SC 全量双权重 rodata 已 ≈1394KB, bin ~7.0MB, OTA 槽(7.75MB)
    #   余量仅 ~0.75MB —— 若 JP 也按全量 UNION 烘焙再 +1.4MB, bin ~8.4MB 必超 OTA 槽。
    #   JP 子集含假名 + 中日 UI 文案全字符 + 语言名(简体中文/日本語), 保证:
    #     ① 日文 UI 文案全覆盖(2026-09-11 运行中切语言不变量维持: 两字体都覆盖中日并集);
    #     ② jan 固件上简体书名常用字(来自 zh ∪ GSC∩UI...)—— GSC 3500 不在 JP 字体里,
    #        动态简体书名生僻字会豆腐(用户已确认可容忍; 装 SD 字体则走 SD 全量不受影响)。
    jp_ui_chars = sorted(set(zh_chars) | set(jp_chars) | lang_name_chars | extra)
    print(f"    -> JP font subset (no GSC-3500): {len(jp_ui_chars)} chars")

    # [2026-12-02 双 SC 产物·用户拍板"e39p1_jan 只是测试用, 尽量不影响所有环境"]:
    #   SC 拆两份, 非 jan 环境回到 2026-11-30 内容(不含假名/日语汉字, bin 不背 +77KB):
    #     · notosanssc_ui_14_{regular,bold}.h     —— 纯中文版: zh ∪ 中文语言名 ∪ GSC 3500 ∪ 补缺
    #                                               (非 jan env 全部用这份; jan env 不引用)
    #     · notosanssc_ui_14_ja_{regular,bold}.h  —— 含假名并集版: 上面全量 ∪ jp ∪ 日本語
    #                                               (仅 jan env 引用; 符号名与纯中文版相同,
    #                                               故 main.cpp 字体对象代码零分支)
    #   语言列表由宏门控(CROSSPOINT_ENABLE_JA)后, 非 jan env 切不到日语 → 纯中文版足够。
    zh_only_lang_names = language_name_chars(ZH_YAML)
    sc_plain_chars = sorted(set(zh_chars) | zh_only_lang_names | gsc1 | extra)
    print(f"    -> SC plain (no JP chars, non-jan envs): {len(sc_plain_chars)} chars"
          f" / SC-ja (union, jan env): {len(ui_chars)} chars")

    # Find or download TTFs in repo-relative cache
    cache = REPO_ROOT / ".cache" / "cjk-fonts"
    cache.mkdir(parents=True, exist_ok=True)
    src_ttfs = {}
    for code, url in TTF_URLS.items():
        path = cache / Path(url).name
        if not path.exists():
            print(f"  downloading {url} -> {path}")
            try:
                import urllib.request

                urllib.request.urlretrieve(url, path)
            except Exception as e:
                sys.exit(f"download failed: {e}\n手动下载后放到 {path} 再跑")
        src_ttfs[code] = path

    with tempfile.TemporaryDirectory() as tmp:
        tmpdir = Path(tmp)

        # Instance every (language, weight) variable font to a static TTF up front.
        # The JP bake also needs the SC static as a per-glyph fallback source
        # (Noto Sans JP has no simplified-only glyphs like 简 U+7B80), so keep all
        # of them available in this temp dir.
        # [2026-10-19] regular 实际取 wght=500(Medium): 墨水屏 BW 渲染(覆盖率非 0 即
        # 全黑)下 w400 的横竖笔画只有 1-2px, 观感比英文 UI 字体浅一截; w500 实测
        # 墨水覆盖 48.3% (w400=42.4%, 修复前的 Thin=22.6%), 笔画稳定 2-3px, 与英文
        # 密度对齐。符号名仍输出 w400/w700(固件契约, 见 bake_one 注释)。
        statics = {}  # (code, weight) -> static TTF path
        for code, src in src_ttfs.items():
            for weight, _ in [(500, "regular"), (700, "bold")]:
                statics[(code, weight)] = instance_variable(src, weight, tmpdir)

        for code, src in src_ttfs.items():
            # [2026-10-26] japanese.yaml 缺失时跳过 JP 字体烘焙(固件已不再引用).
            if code == "JP" and not JP_YAML.exists():
                print("  skip JP font bake (japanese.yaml absent)")
                continue
            # 字形来源: 本语言字面优先(汉字形态符合该语言的书写习惯, 如 直/骨/今 的
            # JP 与 SC 写法不同), 另一语言字面作【逐字形兜底】—— fontconvert 按栈顺序
            # 尝试, 前面的字体缺该码点就往后取, 所以 UNION 里每个码点都保证有字形。
            # SC∩JP 共享的汉字用本语言形态, 各自独有的字(SC 的 简 / JP 的 桁 与假名)
            # 由对方补齐。
            other = "JP" if code == "SC" else "SC"
            for weight, label in [(500, "regular"), (700, "bold")]:
                fontstack = [statics[(code, weight)], statics[(other, weight)]]
                symbol_suffix = "w400" if label == "regular" else "w700"
                prefix = f"notosans{code.lower()}_ui"
                for size in SIZES:
                    if code == "SC":
                        # [2026-12-02 双 SC 产物] 纯中文版(所有环境 bin 都有; jan 不引用)
                        out_h = FONT_DIR / f"{prefix}_{size}_{label}.h"
                        bake_one(prefix, fontstack,
                                 intervals_from_codepoints(sc_plain_chars), size,
                                 out_h, symbol_suffix)
                        # 含假名并集版(仅 jan env include; 符号名与纯中文版相同,
                        # 故两份 .h 永远不会同时编入, 无符号冲突; 见 build-font-ids.sh 的
                        # NOTOSANSSC_UI_14_JA_FONT_ID 哈希块)。
                        ja_out = FONT_DIR / f"{prefix}_{size}_ja_{label}.h"
                        bake_one(prefix, fontstack,
                                 intervals_from_codepoints(ui_chars), size,
                                 ja_out, symbol_suffix)
                    else:
                        # [2026-12-02] JP 用子集(不含 GSC 3500, 保 OTA 槽)—— 见上方分区策略注释。
                        out_h = FONT_DIR / f"{prefix}_{size}_{label}.h"
                        bake_one(prefix, fontstack,
                                 intervals_from_codepoints(jp_ui_chars), size,
                                 out_h, symbol_suffix)

    print("done.")


if __name__ == "__main__":
    main()