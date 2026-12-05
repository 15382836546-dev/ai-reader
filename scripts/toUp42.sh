#!/bin/sh
# toUp42.sh —— 4.2" 屏(env:e39p1_42, 800x480)专用: 与 toUp.sh 同行为, 面板锁定 e39p1_42。
# 用法: sh toUp42.sh [N]     N = 按上键次数(默认 1), 按完补一次 confirm 再抓屏。
# 等价: sh toUp.sh [N] 42   /   python3 screen42.py --shot --key u --count N -c
cd "$(dirname "$0")" || exit 1
exec python3 screen42.py --shot --key u --count "${1:-1}" -c
