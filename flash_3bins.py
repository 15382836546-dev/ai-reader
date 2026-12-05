#!/usr/bin/env python3
# flash_3bins.py
# ---------------------------------------------------------------------------
# 跨平台 ESP 固件烧录脚本(Windows / macOS / Linux 通用)。
# 把三个标准 bin 放在本 .py 同目录下即可：
#   bootloader.bin  @ 0x0
#   partitions.bin  @ 0x8000
#   firmware.bin    @ 0x10000
#
# 不依赖任何本机固定路径：
#   - bin 文件: 取本脚本所在目录(与 .py 同目录)
#   - esptool : 自动探测(PATH 中的 esptool / esptool.py, 或常见 PlatformIO 位置)
#   - 串口    : 不指定 --port 时自动探测 ESP 端口(按 VID 筛选, 多候选可交互选择)
#   - 串口/芯片/波特/esptool 路径 全部可用参数覆盖
#
# 用法(Windows)：
#   python flash_3bins.py                         # 自动探测 ESP 端口 + esp32s3 烧录同目录三文件
#   python flash_3bins.py --port COM5            # 手动指定串口(不指定则自动找)
#   python flash_3bins.py --chip esp32c3         # 指定芯片
#   python flash_3bins.py --esptool C:\...\esptool.py   # 手动指定 esptool
#   python flash_3bins.py boot.bin part.bin app.bin      # 手动指定三个文件路径(顺序固定)
# ---------------------------------------------------------------------------
import os
import sys
import shutil
import argparse
import subprocess

# 本脚本所在目录 —— bin 文件默认就放这里
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))

# 默认三个 bin(与 .py 同目录, 标准命名)
DEFAULTS = {
    "bootloader": os.path.join(SCRIPT_DIR, "bootloader.bin"),
    "partitions": os.path.join(SCRIPT_DIR, "partitions.bin"),
    "firmware":   os.path.join(SCRIPT_DIR, "firmware.bin"),
}

# 角色 -> 标准烧录地址
ADDR = {
    "bootloader": "0x0",
    "partitions": "0x8000",
    "firmware":   "0x10000",
}

# 可覆盖的默认值
DEFAULT_CHIP = "esp32s3"
DEFAULT_BAUD = "921600"

# 端口不写死: 不指定 --port 时脚本自动探测 ESP 端口(见 auto_detect_port)
# ESP 开发板常见 USB 芯片 VID(用于自动识别单片机端口)
#   0x303A = Espressif 官方(ESP32-S3/C3 原生 USB CDC)
#   0x10C4 = Silicon Labs CP210x
#   0x1A86 = WCH CH340/CH343/CH9102
#   0x0403 = FTDI
ESP_VIDS = (0x303A, 0x10C4, 0x1A86, 0x0403)


def find_esptool(explicit=None):
    """自动找 esptool：显式路径 > PATH(esptool/esptool.py) > 常见 PlatformIO 位置。"""
    if explicit:
        if not os.path.exists(explicit):
            sys.exit(f"指定的 esptool 不存在: {explicit}")
        return explicit

    # 1) PATH 中的可执行文件(推荐: pip install esptool 后会暴露 esptool 命令)
    for name in ("esptool", "esptool.py"):
        p = shutil.which(name)
        if p:
            return p

    # 2) 常见 PlatformIO 安装位置(跨平台, 不写死某台机器)
    home = os.path.expanduser("~")
    candidates = [
        os.path.join(home, ".platformio", "packages", "tool-esptoolpy", "esptool"),
        os.path.join(home, ".platformio", "packages", "tool-esptoolpy", "esptool.py"),
        os.path.join(home, ".espressif", "tools", "esptool_py", "esptool", "esptool.py"),
    ]
    for c in candidates:
        if os.path.exists(c):
            return c

    sys.exit(
        "找不到 esptool。请任选一种:\n"
        "  1) pip install esptool  (之后 esptool 会在 PATH 中)\n"
        "  2) 用 --esptool 指定 esptool/esptool.py 的完整路径"
    )


def auto_detect_port():
    """自动探测 ESP 端口。

    返回端口字符串(如 'COM5' / '/dev/cu.usbmodem1101')。
    若本地没有 pyserial 无法枚举, 返回 None —— 主流程会改为不传 --port,
    直接交给 esptool 自身去做端口自动探测。
    """
    try:
        import serial.tools.list_ports
    except Exception:
        print("提示: 未安装 pyserial, 无法本地枚举串口; 将交由 esptool 自动选择端口。")
        return None

    ports = list(serial.tools.list_ports.comports())
    if not ports:
        print("提示: 未枚举到任何串口, 将交由 esptool 自动选择端口。")
        return None

    esp_ports = [p for p in ports if p.vid in ESP_VIDS]
    if esp_ports:
        candidates = esp_ports
    else:
        # 没有典型 ESP VID 时, 排除明显不是单片机的伪串口(蓝牙/wlan 等), 避免误选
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
    ap = argparse.ArgumentParser(
        description="用 esptool 烧录 bootloader/partitions/firmware 三个 bin(与脚本同目录)"
    )
    ap.add_argument("files", nargs="*",
                    help="可选: 手动指定 <bootloader> <partitions> <firmware> 三个文件(顺序固定)")
    ap.add_argument("--port", default=None,
                    help="串口, 如 COM3 / COM5 / /dev/cu.usb*；不指定则自动探测 ESP 端口")
    ap.add_argument("--chip", default=DEFAULT_CHIP, help="芯片型号, 如 esp32s3 / esp32c3")
    ap.add_argument("--baud", default=DEFAULT_BAUD, help="波特率, 默认 921600")
    ap.add_argument("--esptool", default=None, help="手动指定 esptool / esptool.py 路径")
    args = ap.parse_args()

    # 文件来源: 命令行指定 or 同目录默认
    if args.files:
        if len(args.files) != 3:
            ap.error("手动指定时必须给 3 个文件: <bootloader> <partitions> <firmware>")
        paths = {
            "bootloader": args.files[0],
            "partitions": args.files[1],
            "firmware":   args.files[2],
        }
    else:
        paths = DEFAULTS

    # 烧录前先校验文件存在, 避免 esptool 报晦涩的 "No such file"
    missing = [p for p in paths.values() if not os.path.exists(p)]
    if missing:
        sys.exit(
            "以下文件不存在(把 bin 放到脚本同目录, 或用参数指定路径):\n  "
            + "\n  ".join(missing)
        )

    esp = find_esptool(args.esptool)
    # 若 esptool 是 .py 脚本, 用当前 python 解释器(sys.executable)运行, 避免 macOS 上
    # "#!/usr/bin/env python" 找不到解释器(系统只有 python3 别名)而直接失败。
    if esp.lower().endswith(".py"):
        run = [sys.executable, esp]
    else:
        run = [esp]

    # 端口: 显式 --port 优先; 否则自动探测(可能返回 None 表示委托 esptool 自己选)
    if args.port:
        port = args.port
    else:
        port = auto_detect_port()

    cmd = run + ["--chip", args.chip]
    if port:
        cmd += ["--port", port]
    else:
        print("未指定 --port 且本地无法探测, 交由 esptool 自动选择端口...")
    cmd += ["--baud", str(args.baud), "write-flash"]
    # 按地址从小到大排, 清晰且顺序无关紧要
    for key in ("bootloader", "partitions", "firmware"):
        cmd += [ADDR[key], paths[key]]

    print("执行:", " ".join(cmd))
    subprocess.run(cmd, check=True)
    print("烧录完成 ✅")


if __name__ == "__main__":
    main()
