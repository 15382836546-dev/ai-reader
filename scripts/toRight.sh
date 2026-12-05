#!/bin/sh
# toRight.sh —— 按 N 次【右键】, 再补一次 confirm(c), 然后抓一张屏。
#
# 用法: sh toRight.sh [N] [面板]
#   N    : 按键次数(默认 1)。等价于 python3 screen.py --shot --key r --count N -c
#          例: sh toRight.sh 3   => --count 3
#   面板 : 可选。不填 = auto —— screen.py 按设备上报的帧字节数自动匹配, 两种屏通用。
#            42 / e39p1_42  -> 4.2"  SE0450NQW03   800x480 (48000 字节, env:e39p1_42)
#            39 / e39p1     -> 3.98" SSD1680/UC8279 768x552 (52992 字节, env:e39p1)
#          也可用环境变量: PANEL=e39p1_42 sh toRight.sh 3
#   4.2" 专用便捷入口(面板锁定, 用法相同): sh toRight42.sh [N]
#
# 面板背景(2026-09-03): 早期 screen.py 把 768x552 写死, 拿去抓 4.2" 屏时按 552 行
#   去索引 48000 字节, 第 500 行就越界崩在 IndexError 上。现改为"预设表 + 按设备上报
#   字节数自动匹配", 以后新增屏只需往 PANEL_PRESETS 加一行。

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
exec python3 screen.py --shot --key r --count "$COUNT" -c $PANEL_ARG
