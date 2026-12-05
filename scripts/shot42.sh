#!/bin/sh
# 4.2" (env:e39p1_42, 800x480) 抓一张屏 -> shot.png
cd "$(dirname "$0")" && exec python3 screen42.py --shot
