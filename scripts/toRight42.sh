#!/bin/sh
# toRight42.sh —— 4.2" 屏(env:e39p1_42, 800x480)专用: 与 toRight.sh 同行为, 面板锁定 e39p1_42。
# 用法: sh toRight42.sh [N]     N = 按右键次数(默认 1), 按完补一次 confirm 再抓屏。
# 等价: sh toRight.sh [N] 42   /   python3 screen42.py --shot --key r --count N -c
cd "$(dirname "$0")" || exit 1
exec python3 screen42.py --shot --key r --count "${1:-1}" -c
