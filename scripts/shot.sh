#!/bin/sh
# 抓一张屏 -> shot.png(默认 3.98" 二进制模式, 快)
#
# 用法:
#   sh shot.sh            # 二进制抓屏(约 5s)。若开着串口监视器, 监视器里会刷一屏二进制乱码。
#   sh shot.sh --hex      # HEX 文本抓屏(约 10s)。串口监视器里是可读 hex 文本, 无乱码。
#   sh shot_hex.sh        # 上式的一键入口。
#
# 乱码说明: 设备回传的裸帧与日志共用同一个 USB CDC 通道, PC 侧屏蔽不掉; 想彻底不刷乱码
#           就用 --hex(代价是数据量翻倍)。另外协议头 SCREENSHOT_START 若被注释, 抓屏会
#           超时重试 3 次、白吐 3 份裸帧 —— 那是乱码量最大的情况, 见 screen.py 顶部【协议】。
cd "$(dirname "$0")" || exit 1
if [ "$1" = "--hex" ] || [ "$1" = "hex" ]; then
  exec python3 screen.py --shot --hex
fi
exec python3 screen.py --shot
