#!/usr/bin/env python3
# esp_log.py
# ---------------------------------------------------------------------------
# 跨平台 ESP 串口日志抓取脚本(Windows / macOS / Linux 通用)。
# 功能：
#   1. 不指定 --port 时自动探测 ESP 端口(按芯片 VID 筛选, 多候选可交互选择)
#   2. 实时把串口输出写入本脚本同目录下的 log.log
#   3. 终端同时显示(便于实时观察, 可用 --quiet 关掉)
#   4. 按 Ctrl+C 优雅退出并关闭日志文件
#
# 依赖: pyserial  (pip install pyserial)
# 用法(Windows)：
#   python esp_log.py                  # 自动探测端口, 115200 波特, 写 log.log
#   python esp_log.py --baud 115200   # 显式波特率
#   python esp_log.py --port COM5     # 手动指定端口(跳过自动探测)
#   python esp_log.py --out my.log    # 自定义输出文件名
#   python esp_log.py --quiet         # 只写文件, 不在终端打印
# ---------------------------------------------------------------------------
import os
import sys
import time
import argparse
import serial
import serial.tools.list_ports

# 本脚本所在目录 —— log.log 默认就生成在这里
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
DEFAULT_LOG = os.path.join(SCRIPT_DIR, "log.log")
DEFAULT_BAUD = 115200

# 端口自动探测用的 ESP 芯片常见 USB VID
#   0x303A = Espressif 官方(ESP32-S3/C3 原生 USB CDC)
#   0x10C4 = Silicon Labs CP210x
#   0x1A86 = WCH CH340/CH343/CH9102
#   0x0403 = FTDI
ESP_VIDS = (0x303A, 0x10C4, 0x1A86, 0x0403)


def auto_detect_port():
    """枚举串口并按 ESP VID 优先筛选, 多候选时交互选择, 返回端口字符串。"""
    ports = list(serial.tools.list_ports.comports())
    if not ports:
        sys.exit("未枚举到任何串口。请用 --port 手动指定, 或检查板子是否已连接/驱动是否正常。")

    esp_ports = [p for p in ports if p.vid in ESP_VIDS]
    if esp_ports:
        candidates = esp_ports
    else:
        # 没有典型 ESP VID 时, 排除蓝牙/wlan 等伪串口, 避免误选
        exclude = ("bluetooth", "wlan", "wi-fi", "wireless")
        real = [p for p in ports if not any(k in (p.description or "").lower() for k in exclude)]
        candidates = real if real else ports

    if len(candidates) == 1:
        print(f"自动探测到端口: {candidates[0].device}")
        return candidates[0].device

    # 多个候选: 列出供参考, 交互环境下让用户选, 否则取第一个
    print("检测到多个串口:")
    for i, p in enumerate(candidates):
        tag = "  <- ESP 芯片 VID" if p.vid in ESP_VIDS else ""
        print(f"  [{i}] {p.device}  {p.description}{tag}")
    if sys.stdin.isatty():
        try:
            sel = input(f"请选择端口 [0-{len(candidates) - 1}, 默认 0]: ").strip()
            idx = 0 if sel == "" else int(sel)
            return candidates[idx].device
        except (ValueError, EOFError, IndexError):
            print("输入无效, 使用第一个候选。")
            return candidates[0].device
    else:
        print(f"非交互环境, 自动使用第一个候选: {candidates[0].device}")
        return candidates[0].device


def main():
    ap = argparse.ArgumentParser(description="抓取 ESP 串口日志并写入 log.log")
    ap.add_argument("--port", default=None,
                    help="串口, 如 COM3 / /dev/cu.usb*；不指定则自动探测 ESP 端口")
    ap.add_argument("--baud", type=int, default=DEFAULT_BAUD, help="波特率, 默认 115200")
    ap.add_argument("--out", default=DEFAULT_LOG, help="输出日志文件路径, 默认脚本同目录 log.log")
    ap.add_argument("--quiet", action="store_true", help="只写文件, 不在终端打印")
    args = ap.parse_args()

    port = args.port or auto_detect_port()
    print(f"打开串口 {port} @ {args.baud} ... (Ctrl+C 停止, 日志写入 {args.out})")

    try:
        ser = serial.Serial(port, args.baud, timeout=1)
    except serial.SerialException as e:
        sys.exit(f"无法打开串口 {port}: {e}")

    # 追加模式: 多次运行累积, 每次用分隔行标记 session; 如需清掉旧日志先删 log.log
    logf = open(args.out, "a", encoding="utf-8", newline="")
    start = time.strftime("%Y-%m-%d %H:%M:%S")
    logf.write(f"\n===== session start {start}  port={port} baud={args.baud} =====\n")
    logf.flush()

    try:
        while True:
            raw = ser.readline()
            if not raw:
                continue  # 超时无数据, 继续循环(不阻塞退出)
            text = raw.decode("utf-8", errors="replace")
            if not args.quiet:
                sys.stdout.write(text)
                sys.stdout.flush()
            logf.write(text)
            logf.flush()
    except KeyboardInterrupt:
        # 用户按 Ctrl+C: 停止读取, 进入 finally 关闭
        print("\n收到 Ctrl+C, 正在关闭...")
    finally:
        end = time.strftime("%Y-%m-%d %H:%M:%S")
        logf.write(f"===== session end {end} =====\n")
        logf.close()
        ser.close()
        print(f"日志已保存到: {args.out}")


if __name__ == "__main__":
    main()
