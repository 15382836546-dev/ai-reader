#!/bin/sh
# 抓一张屏 -> shot.png(HEX 文本模式)
# 与 shot.sh 的区别: 设备把帧编码成 ASCII 十六进制回传, 串口监视器里是可读文本,
# 不会刷一屏二进制乱码。代价: 数据量翻倍, 115200bps 下约 9~10s(二进制模式约 5s)。
# 需要固件支持 CMD:SCREENSHOT_HEX(见 src/main.cpp handleSerialCmd)。
cd "$(dirname "$0")" || exit 1
exec python3 screen.py --shot --hex
