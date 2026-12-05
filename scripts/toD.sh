#!/bin/sh
# toL.sh —— 按 N 次【左键】(不补 confirm), 然后抓一张屏。
#   与 toLeft.sh 的区别: toLeft.sh 按完会再补一次 confirm(c); 本脚本只按左键。
#
# 用法: sh toL.sh [N] [面板]
#   N    : 按键次数(默认 1)。等价于 python3 screen.py --shot --key l --count N
#   面板 : 可选。不填 = auto —— screen.py 按设备上报的帧字节数自动匹配, 两种屏通用。
#            42 / e39p1_42  -> 4.2"  SE0450NQW03   800x480 (48000 字节, env:e39p1_42)
#            39 / e39p1     -> 3.98" SSD1680/UC8279 768x552 (52992 字节, env:e39p1)
#          也可用环境变量: PANEL=e39p1_42 sh toL.sh 3
#   4.2" 专用便捷入口(面板锁定, 用法相同): sh toL42.sh [N]
#
# 注: 早期本脚本没有 cd, 只有先在 scripts/ 目录下才能跑; 现已补上, 任意目录都能调用。

cd "$(dirname "$0")" || exit 1   # 切到脚本自身目录, 这样无论在哪调用都能找到同目录的 screen.py

COUNT="${1:-1}"                  # $1 = 按键次数, 没传则默认 1

# 面板选择: 第二参数 > 环境变量 PANEL > 留空(留给 screen.py 的 --panel auto 自动匹配)
PANEL="${2:-${PANEL:-}}"
case "$PANEL" in
  ""|auto)      PANEL_ARG="" ;;
  42|e39p1_42)  PANEL_ARG="--panel e39p1_42" ;;
  39|e39p1)     PANEL_ARG="--panel e39p1" ;;
  *)            PANEL_ARG="--panel $PANEL" ;;   # 透传, 未知值交给 screen.py 报错
esac

# shellcheck disable=SC2086  # $PANEL_ARG 故意不加引号: 要拆成 "--panel" 与面板名两个参数
exec python3 screen.py --shot --key d --count "$COUNT" $PANEL_ARG
