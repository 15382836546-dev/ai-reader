#!/bin/sh
# toL42.sh —— 4.2" 屏(env:e39p1_42, 800x480)专用: 与 toL.sh 同行为, 面板锁定 e39p1_42。
# 用法: sh toL42.sh [N]     N = 按左键次数(默认 1), 只按左键(不补 confirm)再抓屏。
# 等价: sh toL.sh [N] 42   /   python3 screen42.py --shot --key l --count N
cd "$(dirname "$0")" || exit 1
exec python3 screen42.py --shot --key l --count "${1:-1}"
