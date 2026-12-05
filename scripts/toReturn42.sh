#!/bin/sh
# toReturn42.sh —— 4.2" 屏(env:e39p1_42, 800x480)专用: 与 toReturn.sh 同行为, 面板锁定 e39p1_42。
# 用法: sh toReturn42.sh [N]     N = 按 back/返回 次数(默认 1), 然后抓屏。
# 等价: sh toReturn.sh [N] 42   /   python3 screen42.py --shot --key b --count N
cd "$(dirname "$0")" || exit 1
exec python3 screen42.py --shot --key b --count "${1:-1}"
