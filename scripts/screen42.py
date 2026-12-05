#!/usr/bin/env python3
"""4.2" 屏(env:e39p1_42, 800x480)专用抓屏入口 —— screen.py 的薄封装。

【为什么单独建这个文件】
  4.2" 玻璃(SE0450NQW03)与 3.98" 是同主板不同屏, 帧缓冲尺寸从 768x552(52992B) 变成
  800x480(48000B)。老版 screen.py 把 768x552 写死, 抓 4.2" 时按 552 行去索引 48000 字节,
  第 500 行就越界崩在 IndexError 上。
  现在 screen.py 已改成"预设表 + auto 自动匹配"(两种屏共用一套脚本), 本文件只是把
  默认面板**锁定**成 e39p1_42, 省得每次敲 --panel; 同时它提供的显式报错更直白:
  若实际插的是 3.98" 设备, 会直接提示"期望 48000 字节但设备发了 52992 字节"。

【用法】与 screen.py 完全一致, 只是默认 --panel 换成 e39p1_42:
  python3 screen42.py                      # 抓一张(4.2", 默认顺时针旋 90°)
  python3 screen42.py --rotate 0           # 导出原始横置帧缓冲 800x480
  python3 screen42.py --key r --count 3 --shot
  python3 screen42.py --cmd SCREENSHOT_DIFF
  python3 screen42.py --hex                 # HEX 文本抓屏: 串口监视器里不刷二进制乱码(约慢一倍)
  python3 screen42.py --ping

  想临时抓 3.98" 屏也行(覆盖默认值即可): python3 screen42.py --panel e39p1
  或者直接用 screen.py(它默认 --panel auto, 两种屏都认)。

【导出】老脚本若 `from screen42 import ...`, 这里把 screen 的公开符号全部转出。
"""

import sys
import os

# 让本文件与 screen.py 同目录时可被直接 import(双击/从别处 cd 过来都能跑)
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import screen  # noqa: E402  (必须先插 sys.path, 故放在 import 之后)

# 核心一行: 把默认面板锁成 4.2"。screen.main() 里 argparse 的 default=DEFAULT_PANEL
# 是在【调用时】才读取模块全局, 所以这里改全局值对 main() 生效。
screen.DEFAULT_PANEL = "e39p1_42"

# 向后兼容: 老代码可能从 screen42 import PANEL_W/PANEL_H/FRAME_BYTES, 一并覆盖成 4.2" 的值。
PANEL_PRESETS = screen.PANEL_PRESETS
PANEL_W = screen.PANEL_PRESETS["e39p1_42"]["w"]
PANEL_H = screen.PANEL_PRESETS["e39p1_42"]["h"]
FRAME_BYTES = PANEL_W * PANEL_H // 8  # 48000


def main():
    """【作用】以 4.2" 默认面板启动 screen.py 的完整 CLI。
    【入参】无(命令行参数由 screen.main() 内的 argparse 解析)。
    【返回值】无。
    """
    print(f"[screen42] 面板预设 = e39p1_42 ({PANEL_W}x{PANEL_H}, 帧缓冲 {FRAME_BYTES} 字节)")
    print("[screen42] 若要抓 3.98\" 屏, 加 --panel e39p1(或直接用 screen.py, 它默认 auto)")
    screen.main()


if __name__ == "__main__":
    main()
