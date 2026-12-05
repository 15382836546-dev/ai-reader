#!/usr/bin/env python3
"""
通过串口把 ESP32-S3 阅读器 sdcard 上的目录(默认 /cloud)整包拉回电脑桌面。

固件侧: 在串口 monitor 里发 `CMD:PULL`(或 `CMD:PULL /sdcard` 指定别的目录),
         设备会按如下协议把文件二进制流推回来:
   PULL_BEGIN <file_count> <total_bytes>
   FILE <relpath> <size_bytes>\\n<原始字节 size_bytes 个>
   ...
   PULL_END <ok_count> <err_count>
(二进制无需转义 —— FILE 行给出字节数, PC 端按数精确读取即可)

本脚本: 连上串口 → 发 `CMD:PULL [root]` → 解析流 → 把文件按相对路径重建到桌面
         (默认 ~/Desktop/crosspoint_cloud, 可用 --dest 改; root 用 --root 改)。

用法:
  python3 pull_cloud.py                 # 自动探测端口, 拉 /cloud → ~/Desktop/crosspoint_cloud
  python3 pull_cloud.py /dev/cu.xxx     # 手动指定串口
  python3 pull_cloud.py --root /sdcard --dest ~/Downloads/cloud_backup
依赖: pyserial  (pip3 install pyserial)
"""
import sys
import os
import time
import glob
import argparse

try:
    import serial
except ImportError:
    sys.exit("请先安装 pyserial: pip3 install pyserial")


def find_port():
    """自动探测 ESP 串口(与 device_reboot.py 同款逻辑)。"""
    ports = glob.glob("/dev/cu.usbmodem*") + glob.glob("/dev/cu.usbserial*")
    return ports[0] if ports else None


def read_exact(ser, n, deadline):
    """从串口精确读取 n 个字节, 直到读满或超过 deadline(秒级时间戳)。返回 bytes。"""
    buf = bytearray()
    while len(buf) < n:
        if time.time() > deadline:
            break
        chunk = ser.read(min(4096, n - len(buf)))
        if not chunk:
            # 没读到东西, 给一点时间让设备继续推(ser.timeout 通常较小)
            time.sleep(0.01)
            continue
        buf.extend(chunk)
    return bytes(buf)


def sanitize_rel(rel):
    """清洗相对路径: 去掉开头 '/', 拒绝 '..' 穿越, 统一用 os.sep。"""
    rel = rel.strip().lstrip("/")
    parts = []
    for p in rel.split("/"):
        if p in ("", ".", ".."):
            continue
        parts.append(p)
    return os.path.join(*parts) if parts else "file.bin"


def main():
    ap = argparse.ArgumentParser(description="Pull /cloud (or other dir) from device SD to Desktop via serial.")
    ap.add_argument("port", nargs="?", default=None, help="串口设备, 缺省自动探测")
    ap.add_argument("--root", default="/cloud", help="设备端要拉取的根目录(默认 /cloud)")
    ap.add_argument("--dest", default=os.path.expanduser("~/Desktop/crosspoint_cloud"),
                    help="本机落盘目录(默认 ~/Desktop/crosspoint_cloud)")
    ap.add_argument("--baud", type=int, default=115200, help="波特率(默认 115200)")
    args = ap.parse_args()

    port = args.port or find_port()
    if not port:
        sys.exit("未找到 ESP 串口设备, 请接上 Type-C 或手动指定: python3 pull_cloud.py /dev/cu.xxx")

    os.makedirs(args.dest, exist_ok=True)
    ser = serial.Serial(port, args.baud, timeout=5)
    ser.setDTR(True)   # 保持 GPIO0 不被拉低, 避免误进下载模式(同 device_reboot 习惯)
    time.sleep(0.3)

    cmd = ("CMD:PULL " + args.root) if args.root not in ("", "/cloud") else "CMD:PULL"
    print(f"[*] 打开 {port}@{args.baud}, 发送: {cmd}")
    ser.write((cmd + "\n").encode("utf-8"))
    ser.flush()

    total_files = total_bytes = ok = err = 0
    state = "idle"          # idle -> begin -> files -> end
    try:
        while True:
            line = ser.readline()
            if not line:
                # 超时没读到行: 若已结束则正常退出, 否则视为设备掉线
                if state in ("end", "idle"):
                    break
                print("[!] 串口读行超时, 设备可能已断开", file=sys.stderr)
                break
            text = line.decode("utf-8", errors="replace").rstrip("\r\n")
            if text.startswith("PULL_BEGIN"):
                parts = text.split()
                total_files = int(parts[1]) if len(parts) > 1 else 0
                total_bytes = int(parts[2]) if len(parts) > 2 else 0
                state = "begin"
                print(f"[*] 开始传输: {total_files} 个文件, 共 {total_bytes} 字节")
            elif text.startswith("PULL_END"):
                parts = text.split()
                ok = int(parts[1]) if len(parts) > 1 else ok
                err = int(parts[2]) if len(parts) > 2 else err
                state = "end"
                print(f"[✓] 传输结束: 成功 {ok}, 失败 {err}")
                break
            elif text.startswith("PULL_ERR"):
                print(f"[!] 设备报错: {text}", file=sys.stderr)
                break
            elif text.startswith("FILE "):
                # FILE <relpath> <size>  —— relpath 可能含空格, 取前两个 token 外全部当路径
                _, _, rest = text.partition("FILE ")
                toks = rest.split(None, 1)
                size = int(toks[0])
                rel = toks[1] if len(toks) > 1 else "file.bin"
                safe = sanitize_rel(rel)
                out_path = os.path.join(args.dest, safe)
                os.makedirs(os.path.dirname(out_path), exist_ok=True)
                deadline = time.time() + max(60, size / 5000.0 + 30)
                data = read_exact(ser, size, deadline)
                if len(data) != size:
                    print(f"[!] 文件截断 {safe}: 期望 {size} 实得 {len(data)}", file=sys.stderr)
                    err += 1
                    continue
                with open(out_path, "wb") as f:
                    f.write(data)
                ok += 1
                if ok % 20 == 0 or size > 100000:
                    print(f"    [{ok}/{total_files}] {safe} ({size} B)")
            else:
                # 忽略其它日志(如设备回显的 'cmd:PULL'、其它 LOG 行)
                pass
    finally:
        ser.close()

    if state == "end" or ok > 0:
        print(f"[✓] 完成: 成功 {ok} 个文件 → {args.dest}")
        if err:
            print(f"[!] 有 {err} 个文件失败, 见上方提示", file=sys.stderr)
        sys.exit(1 if err else 0)
    else:
        sys.exit("[!] 未收到有效传输(检查设备是否已烧录含 CMD:PULL 的固件、SD 是否已挂载)")


if __name__ == "__main__":
    main()
