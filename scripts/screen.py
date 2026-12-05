#!/usr/bin/env python3
"""ESP e-ink USB 串口截图 + 按键注入工具(纯 POSIX, 免 pyserial)

【功能】
  1. 抓屏: 通过 CMD:SCREENSHOT 从 ESP32-S3 设备读取 1bpp 帧缓冲并保存为 PNG。
  2. 按键注入: 通过 CMD:KEY 远程模拟按键(left/right/up/down/confirm/back/power),
     可选每次按键后自动抓屏(--shot), 用于自动化遍历界面。
  3. 离线旋转: 不连设备, 对已有截图做旋转/翻转重导(--rotate-png)。

【帧缓冲格式】(已对照源码 src/main.cpp:1336)
  - 1 bit per pixel, 0xFF = 白, 0x00 = 黑(bit 为 0 = 墨点)
  - 行优先, 每行 8 像素/字节, MSB 在前
  - 尺寸随固件/屏型变化, 见下方【面板几何】。默认 auto 自动识别, 不用手工指定。
  - 本设备物理屏 = 帧缓冲顺时针旋转 90°, 默认用 --rotate 修正

【面板几何】(2026-09-03 起不再写死 768x552)
  同一块主板可能配不同玻璃, 帧缓冲尺寸随之变化:
    env:e39p1     (3.98") 768x552 -> 52992 字节
    env:e39p1_42  (4.2")  800x480 -> 48000 字节
  默认 --panel auto: 按设备 SCREENSHOT_START 上报的字节数自动匹配, 两种屏共用一条命令。
  历史坑: 写死 768x552 的版本去抓 4.2", 48000 字节按 552 行索引在第 500 行越界 -> 裸 IndexError。
  也可显式 --panel e39p1_42 或 --width 800 --height 480(两者须成对)。

【用法】
  python3 screen.py                          # 默认端口 /dev/cu.usbmodem1301(auto 识别屏型)
  python3 screen.py --port /dev/cu.usb*      # 指定端口(不存在时自动扫描 /dev/cu.usb*)
  python3 screen.py --rotate 0               # 不旋转: 导出原始帧缓冲(横置)
  python3 screen.py --panel e39p1_42         # 显式指定 4.2" 屏(尺寸不符会明确报错)
  python3 screen.py --width 800 --height 480 # 手工指定帧缓冲尺寸(须成对)
  python3 screen.py --rotate-png shot.png    # 不连设备, 只把已有截图按角度重导一张
  python3 screen.py --cmd SCREENSHOT_DIFF    # 同时导出当前帧与差分基线帧两图
  python3 screen.py --hex                    # HEX 文本抓屏: 开着串口监视器也不刷二进制乱码(约慢一倍)
  sh shot_hex.sh                             # 上式的一键入口(等价于 --shot --hex)
  python3 screen.py --out shot.png           # 指定输出文件名
  python3 screen.py --ping                   # 仅发 CMD:SER 验证双向通信(不传大帧)
  python3 screen42.py                        # 等价于 --panel e39p1_42 的便捷入口(4.2" 专用)

【按键注入(需固件支持 CMD:KEY, 见 src/main.cpp handleSerialCmd)】
  python3 screen.py --key l                              # 按一次左键
  python3 screen.py --key r --count 5                     # 连按 5 次右键
  python3 screen.py --key c --delay 1.5                   # 按确认键, 等 1.5s(慢屏加大 delay)
  python3 screen.py --key r --count 3 --shot              # 【按完 3 次后】才抓 1 张(写 --out)
  python3 screen.py --key d --count 3 --shot-each         # 【每次按键后各抓 1 张】(out_01/_02/_03)
  # 注: 2026-09-08 起 u/d 在【下发时】互换(--key u 实际发 d, 反之亦然), 与固件 Up/Down 物理键值
  #     对调配套; 命令行语义不变(u=上/上一项, d=下/下一项), 运行时会打印 "u/d 互换" 提示行。
  python3 screen.py --key r --count 3 --shot -c           # 按 3 次右键 -> 再按 1 次确认 -> 抓 1 张
  python3 screen.py --key p                               # 按电源键(短按 = 确认, 见 MappedInputManager)
  python3 screen.py --hold 600                           # 长按确认键 600ms(发 CMD:KEYHOLD c 600; 占位, 需固件支持)

  --shot 与 --shot-each 的区别(易混):
    --shot      : 按完 --count 次 -> 抓 1 张      -> 想看"连按后的最终界面"
    --shot-each : 每按 1 次 -> 抓 1 张, 共 N 张    -> 想逐页记录"每一步界面"
    两个都给时优先 --shot-each。--count 1 时两者等价。
  -c / --confirm-last : 在 --key 序列【全部按完之后】再补发一次 confirm(c), 然后才走末次截图。
                        典型用途: 翻 N 页后按确认进入某界面, 想抓"进入后"那一帧。
  --hold <ms>          : 长按指定键 <ms> 毫秒(发 CMD:KEYHOLD <key> <ms>), 触发"长按"语义。
                        不给 --key 时默认 c(confirm)。例:
                          python3 screen.py --hold 600                 # 长按确认键 600ms
                          python3 screen.py --key c --hold 600 --shot  # 长按确认 600ms 后抓一张
                        ⚠ 当前固件尚未实现 CMD:KEYHOLD(本命令为占位 shell):
                          现在发它设备不回 KEY_OK, 不会真正触发长按(仍走短按/无反应);
                          待固件补 injectButtonHold + getHeldTime 计入合成按住时长后, 才能真触发书签等长按时序。

  按键名: b=back c=confirm l=left r=right u=up d=down p=power

【发其它 CMD: 指令】
  通用命令口在**独立脚本 cmd.py**(不放在本脚本里, 职责分离):
  python3 cmd.py SCREENON            # 点亮屏幕
  python3 cmd.py "KEY c"             # 按确认键
  python3 cmd.py --list              # 列出固件支持的全部命令
  本脚本只管抓屏 + 按键 + 离线旋转三件事。

【前提·极重要】
  1. USB 数据线(不是纯充电线), 设备已唤醒(深睡时 USB 断电)
  2. **抓屏必须独占串口**: 关闭 PlatformIO / VSCode 串口监视器!
     监视器会截走字节流导致只收到 52957/52992 而超时。
  3. 本脚本用纯 POSIX(termios/os.read/select), 不依赖 pyserial,
     且不触碰 DTR/RTS(避免 ESP32 复位)。关 HUPCL/CRTSCTS。

【协议】(设备端 src/main.cpp handleSerialCmd)
  发 "CMD:SCREENSHOT\\n" -> 设备 requestUpdateAndWait() 同步渲染 ->
  回 "SCREENSHOT_START:<size>:<ndisp>:<nrend>\\n" + size 字节裸帧 + "SCREENSHOT_END\\n"

  发 "CMD:SCREENSHOT_HEX\\n" -> 同上渲染, 但裸帧编码成 ASCII 十六进制文本:
  回 "SCREENSHOT_HEX_START:<size>:<ndisp>:<nrend>\\n"
     + ceil(size/64) 行(每行 64 字节 -> 128 个 hex 字符 + \\n) + "SCREENSHOT_END\\n"
  【为什么要 HEX】裸帧与设备日志共用同一个 USB CDC 通道(platformio.ini: ARDUINO_USB_CDC_ON_BOOT=1),
     所以任何串口监视器都会把 52KB 裸帧当文本显示 —— 就是你 log 里那屏乱码, PC 侧无法屏蔽,
     只能从编码入手。HEX 模式代价: 数据量翻倍, 115200bps 下约 9~10s(二进制约 5s)。

  ⚠️ 协议头绝不能注释: PC 端靠 SCREENSHOT_START/HEX_START 拿 size 并定位裸帧边界。
     注释掉 -> read_until_line 必然 30s 超时 -> grab() 重试 3 次 -> 设备白吐 3 份裸帧
     (约 159KB 二进制) 却一张图都存不下来。这正是"log 里刷一大堆乱码"的典型成因。
  发 "CMD:KEY <name>\\n" -> 设备 HalGPIO::injectButton() 合成按键 ->
  回 "KEY_OK:<name>" 或 "KEY_ERR:<原因>"
"""

import argparse
import errno
import glob
import os
import select
import struct
import sys
import termios
import time
import zlib
from fcntl import fcntl


# =====================================================================
#  常量
# =====================================================================
# ——— 面板几何预设 ———
# screen.py 早期只服务 3.98"(768x552), 尺寸写死; 后来新增 4.2" 固件 env:e39p1_42(800x480),
# 帧缓冲变成 48000 字节, 按 552 行去索引直接 IndexError(越界在第 500 行)。故改为"预设表 + 按
# 设备上报的 size 自动匹配", 一套脚本同时支持两种屏, 新增屏只需往表里加一行。
PANEL_PRESETS = {
    # 名称: (帧缓冲宽, 帧缓冲高, 默认顺时针旋转角, 说明)
    "e39p1":    {"w": 768, "h": 552, "rotate": 90, "note": "3.98\" SSD1680/UC8279 (768x552)"},
    "e39p1_42": {"w": 800, "h": 480, "rotate": 90, "note": "4.2\" SE0450NQW03 / SSD1680_42 (800x480)"},
}
# 默认 "auto": 按设备上报的帧字节数自动匹配上表 —— 3.98" 和 4.2" 共用一条命令, 换屏不用改脚本。
# screen42.py 会把它改成 "e39p1_42"(显式锁定 4.2"; 若抓到的是 3.98" 屏会给出明确报错)。
DEFAULT_PANEL = "auto"

# 向后兼容别名: 老代码/外部脚本可能直接 import 这两个常量(值固定为 3.98" 的历史默认)。
_LEGACY_PANEL = PANEL_PRESETS["e39p1"]
PANEL_W = _LEGACY_PANEL["w"]
PANEL_H = _LEGACY_PANEL["h"]
FRAME_BYTES = PANEL_W * PANEL_H // 8  # 52992

# 固件 CMD:KEY 支持的按键名(单字母缩写)。下标即 HalGPIO 的 BTN_* 索引:
#   0=back(b) 1=confirm(c) 2=left(l) 3=right(r) 4=up(u) 5=down(d) 6=power(p)
#   固件端同时接受全称(back/confirm/left/right/up/down/power)和单字母, 双向兼容。
KEY_NAMES = ["b", "c", "l", "r", "u", "d", "p"]
KEY_ALIASES = {
    "back": "b", "confirm": "c", "left": "l", "right": "r",
    "up": "u", "down": "d", "power": "p",
}

# [2026-09-08] 脚本侧 u/d 键值互换: 与固件 MappedInputManager.cpp 同日改动配套
#   (固件现在是"逻辑 Up 读物理下键 BTN_DOWN、逻辑 Down 读物理上键 BTN_UP")。
#   固件 CMD:KEY 注入的是【物理键】, 若脚本继续发 u(=物理上键), 到固件会被逻辑 Down 读走, 方向相反;
#   故本表把 --key u / --key up 实际下发成 "d"、--key d / --key down 下发成 "u",
#   使脚本侧语义保持不变: u = 上/上一项, d = 下/下一项。其余按键不受影响。
KEY_SWAP = {"u": "d", "d": "u"}


def resolve_key(name: str) -> str:
    """【作用】把 --key 收到的按键名(短名或全称)归一化成短名, 并应用 u/d 互换(见 KEY_SWAP)。
    【入参】name —— 用户输入的按键名, 如 "u" / "up" / "d" / "down" / "c"。
    【返回值】str —— 真正要下发给固件的短名(已交换 u/d); 未登记的名字原样返回。
    """
    short = KEY_ALIASES.get(name, name)      # 全称 -> 短名(短名原样通过)
    return KEY_SWAP.get(short, short)        # u<->d 互换, 其余按键原样

# ——— HEX 抓屏模式(CMD:SCREENSHOT_HEX) ———
# 裸帧与设备日志共用同一个 USB CDC 通道, 二进制帧在串口监视器里就是一屏乱码, PC 侧无法屏蔽。
# HEX 模式让固件把帧编码成 ASCII 十六进制文本回传, 监视器里即可读, 代价是数据量翻倍、耗时约 2 倍。
# 【必须与固件一致】src/main.cpp handleSerialCmd() 的 "SCREENSHOT_HEX" 分支里 constexpr kHexRowBytes = 64,
#   本端靠它反算"总字节数 = size*2 + 行数"; 两边不一致会导致 read_exact 收不满 -> 超时报错。
K_HEX_ROW_BYTES = 64


class ConfigError(SystemExit):
    """几何/参数配置错误。继承 SystemExit 以便立即报错退出, 不被 grab() 的重试逻辑吞掉。"""


def panel_bytes(w: int, h: int) -> int:
    """【作用】计算 1bpp 帧缓冲的字节数。
    【入参】w/h —— 帧缓冲宽/高(像素)。两者都必须是 8 的倍数(1 字节存 8 像素, 无行内填充)。
    【返回值】该帧缓冲应有的字节数 = w*h/8。
    """
    return w * h // 8


def resolve_geometry(nbytes: int, panel: str = None, width: int = None, height: int = None):
    """【作用】确定"这一帧该按多大来解"。三种来源按优先级: 显式 --width/--height > --panel > 按 size 自动匹配。
    【入参】nbytes —— 设备在 SCREENSHOT_START 里上报的帧字节数(固件 display.getBufferSize(), 可信);
            panel  —— 面板预设名("e39p1"/"e39p1_42"/"auto"/None);
            width/height —— 手工指定尺寸(都给了才生效)。
    【返回值】(w, h)。
    【异常】ConfigError: 指定的尺寸与设备实际上报的字节数不符(典型: 用错屏的脚本抓了另一块屏)。
    """
    if width and height:
        want = panel_bytes(width, height)
        if want != nbytes:
            raise ConfigError(
                f"[ERROR] 手工尺寸 {width}x{height} 需要 {want} 字节, 但设备实际发了 {nbytes} 字节。\n"
                f"        请改用 --panel auto, 或确认 --width/--height 填的是【帧缓冲】尺寸(非物理屏尺寸)。")
        return width, height

    if panel and panel != "auto":
        p = PANEL_PRESETS.get(panel)
        if not p:
            raise ConfigError(f"[ERROR] 未知面板 '{panel}'。可用: {', '.join(PANEL_PRESETS)}")
        want = panel_bytes(p["w"], p["h"])
        if want != nbytes:
            # 这一支正是"拿 3.98 脚本去抓 4.2 屏"的报错现场, 必须把该用哪个参数直接打出来。
            guess = [k for k, v in PANEL_PRESETS.items() if panel_bytes(v["w"], v["h"]) == nbytes]
            hint = (f"\n        设备上报的 {nbytes} 字节对应面板: --panel {guess[0]} "
                    f"({PANEL_PRESETS[guess[0]]['note']})" if guess else
                    "\n        设备上报的字节数不匹配任何已知面板, 请用 --width/--height 手工指定。")
            raise ConfigError(
                f"[ERROR] 面板 '{panel}' 期望 {want} 字节({p['w']}x{p['h']}), "
                f"但设备实际发了 {nbytes} 字节 —— 屏/固件与所选面板不符。{hint}")
        return p["w"], p["h"]

    # auto: 按设备上报的字节数反查预设表(最稳, 换屏无需改命令)
    for name, p in PANEL_PRESETS.items():
        if panel_bytes(p["w"], p["h"]) == nbytes:
            return p["w"], p["h"]
    raise ConfigError(
        f"[ERROR] 帧大小 {nbytes} 字节不匹配任何已知面板(已知: "
        + ", ".join(f"{k}={panel_bytes(v['w'], v['h'])}B" for k, v in PANEL_PRESETS.items())
        + ")。请用 --width/--height 指定, 或在 PANEL_PRESETS 里补一行。")


# =====================================================================
#  串口传输层(纯 POSIX, 免 pyserial)
# =====================================================================
class SerialPortError(RuntimeError):
    """串口层异常(断开 / 被占用 / 读不到数据)。"""


class PosixSerial:
    """纯 POSIX 串口, 不触发 DTR/RTS 复位, 带 readline 回推缓冲。"""
    def __init__(self, port, baud=115200, timeout=20.0):
        self.port = port
        self.timeout = float(timeout)
        # 回推缓冲: readline() 按 4096 字节批量读, 必然会把换行符之后的帧数据也读进来。
        # 若不保留这些"多读的字节", 调用方只取字符串就会把它们丢弃 -> 帧数据永久丢失
        # (实测每次少 16~35 字节, 正是被吞掉的帧头)。故所有读操作都先消费本缓冲。
        self._rxbuf = b""
        try:
            self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        except OSError as e:
            raise SerialPortError(f"无法打开 {port}: {e}")
        self._configure(baud)

    def _configure(self, baud):
        speed = getattr(termios, f"B{baud}")
        attrs = termios.tcgetattr(self.fd)
        attrs[0] = 0                                              # iflag
        attrs[1] = 0                                              # oflag
        attrs[2] = (termios.CS8 | termios.CREAD | termios.CLOCAL)  # cflag: 8N1
        attrs[2] &= ~termios.HUPCL                                 # 关挂断拉低DTR, 防复位
        attrs[2] &= ~termios.CRTSCTS                                # 关硬件流控
        attrs[3] = 0                                              # lflag: raw
        attrs[4] = speed
        attrs[5] = speed
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
        termios.tcflush(self.fd, termios.TCIFLUSH)

    def _wait_readable(self, deadline, max_wait=0.2):
        """【作用】用 select 等到串口可读(有字节进来)或超时。
        【入参】deadline —— time.time() 形式的绝对超时点; max_wait —— 单次 select 最长阻塞秒数
                (切小块是为了让调用方能周期性检查 deadline, 避免长时间卡在 select 里)。
        【返回值】True = 可读(应立刻 os.read); False = 到 deadline 仍不可读或 select 被中断。
        """
        remaining = deadline - time.time()
        if remaining <= 0:
            return False
        try:
            r, _, _ = select.select([self.fd], [], [], min(max_wait, remaining))
        except (OSError, ValueError):
            return False
        return bool(r)

    def _fill(self, deadline):
        if not self._wait_readable(deadline):
            return False
        try:
            chunk = os.read(self.fd, 4096)
        except OSError as e:
            if e.errno in (errno.EAGAIN, errno.EWOULDBLOCK, errno.EINTR):
                return False
            raise SerialPortError(f"读 {self.port} 出错: {e}")
        if not chunk:
            raise SerialPortError(f"设备已断开(读到 EOF)。可能原因: "
                                   "①USB被拔出; ②设备进入深睡; ③数据线非充电线。")
        self._rxbuf += chunk
        return True

    def read(self, n):
        deadline = time.time() + self.timeout
        while len(self._rxbuf) < n:
            if time.time() >= deadline:
                break
            self._fill(deadline)
        out = self._rxbuf[:n]
        self._rxbuf = self._rxbuf[n:]
        return out

    def readline(self):
        """返回一行(含换行符)。换行符之后的字节【留在回推缓冲】, 绝不被丢弃。"""
        deadline = time.time() + self.timeout
        while b"\n" not in self._rxbuf:
            if time.time() >= deadline:
                break
            self._fill(deadline)
        idx = self._rxbuf.find(b"\n")
        if idx < 0:
            line = self._rxbuf
            self._rxbuf = b""
            return line
        line = self._rxbuf[:idx + 1]
        self._rxbuf = self._rxbuf[idx + 1:]  # 关键: 其余字节留给后续 read()
        return line

    def write(self, data):
        os.write(self.fd, data)
        return len(data)

    def reset_input_buffer(self):
        self._rxbuf = b""
        termios.tcflush(self.fd, termios.TCIFLUSH)

    def close(self):
        try:
            os.close(self.fd)
        except Exception:
            pass


# =====================================================================
#  PNG 编解码(纯标准库 zlib/struct)
# =====================================================================
def decode_1bit_png(path: str):
    """【作用】把本工具自己产出的 1-bit 灰度 PNG 解回 bool 网格(True=黑), 用于离线二次旋转。
    【入参】path -- PNG 文件路径。格式必须与 build_png 的输出一致:
                   8 位灰度(bit depth=1, color type=0), 每行前置 filter 字节且 filter=0(None)。
    【返回值】(width, height, pixels)。pixels 为 bool 网格, pixels[y][x] == True 表示该点是墨(黑)。
    """
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"{path} 不是 PNG 文件")
    pos, width, height, idat = 8, None, None, b""
    while pos < len(data):
        length = struct.unpack(">I", data[pos:pos + 4])[0]
        tag = data[pos + 4:pos + 8]
        payload = data[pos + 8:pos + 8 + length]
        if tag == b"IHDR":
            width, height, depth, ctype, _, _, _ = struct.unpack(">IIBBBBB", payload)
            if depth != 1 or ctype != 0:
                raise ValueError(f"只支持 1-bit 灰度 PNG, 实际 depth={depth} ctype={ctype}")
        elif tag == b"IDAT":
            idat += payload
        elif tag == b"IEND":
            break
        pos += 12 + length
    raw = zlib.decompress(idat)
    bpl = (width + 7) // 8
    stride = 1 + bpl
    if len(raw) != stride * height:
        raise ValueError(f"扫描线数据长度异常: {len(raw)} != {stride} * {height}")
    pixels = []
    for y in range(height):
        base = y * stride
        if raw[base] != 0:
            raise ValueError(f"第 {y} 行 filter={raw[base]}, 本函数只支持 filter=0(None)")
        row = []
        for x in range(width):
            byte = raw[base + 1 + x // 8]
            bit = (byte >> (7 - (x % 8))) & 1
            row.append(bit == 0)
        pixels.append(row)
    return width, height, pixels


def build_png(width: int, height: int, pixels) -> bytes:
    """把黑白像素(bool 网格, True=黑)编码为 1-bit 灰度 PNG。"""
    raw = bytearray()
    for y in range(height):
        raw.append(0)  # 每行前置 filter 字节(0 = None)
        for x in range(0, width, 8):
            byte = 0
            for b in range(8):
                if x + b >= width:
                    bit = 1
                else:
                    bit = 0 if pixels[y][x + b] else 1  # 帧缓冲 bit0=黑 -> PNG 0=黑
                byte = (byte << 1) | bit
            raw.append(byte)

    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", width, height, 1, 0, 0, 0, 0)  # 1=bit depth, 0=grayscale
    idat = zlib.compress(bytes(raw), 9)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def framebuffer_to_pixels(fb: bytes, w: int, h: int) -> list:
    """【作用】把 1bpp / MSB-first / 行优先的裸帧缓冲解成 bool 网格(True=黑)。
    【入参】fb -- 裸帧字节串, 长度必须 == w*h/8; w/h -- 帧缓冲宽/高(w 须为 8 的倍数)。
    【返回值】pixels[y][x] == True 表示该点是墨(黑)。
    【异常】ValueError: 帧长度与 w*h/8 不符 —— 给出可读提示而不是裸 IndexError
            (历史坑: 4.2" 屏 48000 字节被按 3.98" 的 768x552 解, 第 500 行越界)。
    """
    bpl = w // 8
    need = bpl * h
    if len(fb) < need:
        raise ValueError(
            f"帧缓冲过短: 收到 {len(fb)} 字节, 按 {w}x{h} 解需要 {need} 字节"
            f"(缺 {need - len(fb)} 字节, 会在第 {len(fb) // bpl} 行越界)。\n"
            f"  多半是屏型/尺寸选错: 4.2\"(e39p1_42) 是 800x480=48000B, 3.98\"(e39p1) 是 768x552=52992B。\n"
            f"  本脚本默认 --panel auto(按设备上报字节数自动匹配); 若手工指定过尺寸请复核。")
    pixels = []
    for y in range(h):
        row = []
        base = y * bpl
        for x in range(w):
            byte = fb[base + x // 8]
            bit = (byte >> (7 - (x % 8))) & 1
            row.append(bit == 0)  # 0 = 墨/黑
        pixels.append(row)
    return pixels


def rotate_pixels(pixels: list, deg: int) -> list:
    """顺时针旋转 bool 网格 90/180/270°。"""
    h = len(pixels)
    w = len(pixels[0]) if h else 0
    if deg == 90:
        return [[pixels[h - 1 - y][x] for y in range(h)] for x in range(w)]
    if deg == 180:
        return [[pixels[h - 1 - y][w - 1 - x] for x in range(w)] for y in range(h)]
    if deg == 270:
        return [[pixels[y][w - 1 - x] for y in range(h)] for x in range(w)]
    return pixels


def flip_horizontal(pixels: list) -> list:
    """水平翻转 bool 网格(左右镜像), 用 --flip-h 开启。"""
    if not pixels:
        return pixels
    return [row[::-1] for row in pixels]


# =====================================================================
#  协议读写
# =====================================================================
def read_exact(ser: PosixSerial, n: int, overall_timeout: float = 60.0) -> bytes:
    """精确读取 n 字节。整体超时保护: 长时间收不满则报错, 提示端口被抢占。"""
    buf = b""
    deadline = time.time() + overall_timeout
    while len(buf) < n:
        if time.time() >= deadline:
            # 关键: 收不满必须报错, 不能静默返回短帧 —— 否则后续会把帧数据当"行"读,
            # 表现为"等 SCREENSHOT_END 超时", 真正的问题(帧没收满)被掩盖。
            raise RuntimeError(
                f"串口读取超时: {overall_timeout:.0f}s 内仅收到 {len(buf)}/{n} 字节"
                f"(缺 {n - len(buf)} 字节)。\n"
                f"  最常见原因: 其它程序(PlatformIO/VSCode 串口监视器)正在占用该端口并截走数据。\n"
                f"  请关闭串口监视器后重试, 或先跑: python3 screen.py --ping")
        chunk = ser.read(n - len(buf))
        if not chunk:
            raise RuntimeError(
                f"串口读取超时: 仅收到 {len(buf)}/{n} 字节。\n"
                f"  最常见原因: 其它程序(PlatformIO/VSCode 串口监视器)正在占用该端口并截走数据。\n"
                f"  请关闭串口监视器后重试, 或先跑: python3 screen.py --ping")
        buf += chunk  # 累加 —— 漏掉这行会"读到就丢", 表现为永远收不满
    return buf


def read_until_line(ser: PosixSerial, marker: str, timeout: float = 30.0) -> str:
    """从串口逐行读取直到遇到以 marker 开头的那一行, 返回该行(不含 \\n)。"""
    deadline = time.time() + timeout
    while time.time() < deadline:
        line = ser.readline()
        text = line.decode("utf-8", "ignore").strip()
        if text.startswith(marker):
            return text
        # 非目标行(设备普通日志)直接丢弃
    raise RuntimeError(
        f"等待 '{marker}' 超时({timeout}s)。\n"
        f"  排查: ① 设备是否唤醒(按电源键); ② 端口是否被串口监视器占用;\n"
        f"        ③ 波特率是否为 115200; ④ 先跑 python3 screen.py --ping\n"
        f"==============================================================")


# =====================================================================
#  端口辅助
# =====================================================================
def resolve_port(preferred: str) -> str:
    """若首选端口不存在, 自动扫描 /dev/cu.usb* 选一个候选。"""
    if os.path.exists(preferred):
        return preferred
    candidates = sorted(glob.glob("/dev/cu.usb*"))
    if not candidates:
        raise SystemExit(
            f"[ERROR] 端口 {preferred} 不存在, 且 /dev/cu.usb* 下无任何串口设备。\n"
            f"        请确认: ① USB 已连接; ② 设备已唤醒(按电源键, 深睡时 USB 会断电消失);\n"
            f"        ③ 换一根数据线(充电线不带数据)。")
    if len(candidates) > 1:
        print(f"[WARN] 检测到多个串口候选: {candidates}")
    print(f"[INFO] 端口 {preferred} 不存在, 自动改用: {candidates[0]}")
    return candidates[0]


def check_port_holders(port: str) -> bool:
    """用 lsof 检测是否有其它进程占用该端口; 有则返回 True 并告警。"""
    try:
        out = os.popen(f"lsof -Fpn {port} 2>/dev/null").read()
    except Exception:
        return False
    me = os.getpid()
    pids = set()
    cur = None
    for line in out.splitlines():
        if not line:
            continue
        tag, val = line[0], line[1:]
        if tag == "p":
            cur = int(val)
        elif tag == "f" and cur is not None and val and val[0].isdigit():
            pids.add(cur)
    pids.discard(me)
    if not pids:
        return False
    print(f"[WARN] 检测到其它进程正在占用 {port}: PID {sorted(pids)}")
    print("       极可能是 PlatformIO / VSCode 串口监视器 —— 它会截走帧数据,")
    print("       导致抓屏超时或图像损坏。请先关闭串口监视器再运行本脚本。")
    return True


# =====================================================================
#  核心操作
# =====================================================================
def do_grab_once(port: str, baud: int, cmd: str, out: str,
                 rotate: int, flip_h: bool = False,
                 panel: str = None, width: int = None, height: int = None):
    """执行一次完整抓屏(打开 -> 发指令 -> 收帧 -> 存盘)。失败抛异常。
    【入参】panel/width/height —— 几何来源, 原样透传给 _save -> resolve_geometry(见该函数说明)。
            留 None 即 "auto": 按设备上报的字节数自动匹配 PANEL_PRESETS, 换屏无需改命令。
    """
    port_now = resolve_port(port)
    print(f"[1/5] 打开串口 {port_now} (baud={baud}, 纯 POSIX, 不触发复位) ...")
    check_port_holders(port_now)
    ser = PosixSerial(port_now, baud, timeout=20)
    try:
        print(f"[2/5] 发送指令: CMD:{cmd}")
        ser.reset_input_buffer()
        ser.write(("CMD:" + cmd + "\n").encode("ascii"))

        if cmd == "SCREENSHOT_DIFF":
            start = read_until_line(ser, "SCREENSHOT_DIFF_START:")
            size = int(start.split(":", 1)[1])
            print(f"[3/5] 收到 DIFF_START, 单帧 size={size} 字节, 开始收当前帧 ...")
            cur = read_exact(ser, size)
            read_until_line(ser, "DIFF_MID")
            print("[4/5] 当前帧收完, 开始收差分基线帧 ...")
            prev = read_exact(ser, size)
            read_until_line(ser, "SCREENSHOT_END")
            _save(cur, out.replace(".png", "_cur.png"), rotate, "当前帧", flip_h,
                  panel, width, height)
            _save(prev, out.replace(".png", "_prev.png"), rotate, "差分基线帧(_prevFb)", flip_h,
                  panel, width, height)
        elif cmd == "SCREENSHOT_HEX":
            # HEX 模式: 帧以 ASCII 十六进制文本回传(串口监视器里可读, 不再刷二进制乱码)。
            #   协议: SCREENSHOT_HEX_START:<size>:<ndisp>:<nrend>\n
            #         + ceil(size/K_HEX_ROW_BYTES) 行(每行 64 字节 -> 128 hex 字符 + '\n')
            #         + SCREENSHOT_END\n
            start = read_until_line(ser, "SCREENSHOT_HEX_START:")
            parts = start.split(":")
            size = int(parts[1])
            ndisp = parts[2] if len(parts) > 2 else "?"
            nrend = parts[3] if len(parts) > 3 else "?"
            print(f"[3/5] 收到 SCREENSHOT_HEX_START, size={size} (显示层非白={ndisp}, 渲染层非白={nrend})")
            if ndisp == "0" and nrend == "0":
                print("       [提示] 两个非白计数都是 0 —— 此刻帧缓冲可能真的是空白。")
            # 总字节数 = hex 字符(size*2) + 每行末尾 1 个换行; 行数按固件固定行宽反算。
            rows = (size + K_HEX_ROW_BYTES - 1) // K_HEX_ROW_BYTES
            total = size * 2 + rows
            print(f"[4/5] 接收 {size} 字节的 HEX 文本({total} 字符, 约需 10 秒) ...")
            text = read_exact(ser, total).decode("ascii", "ignore")
            read_until_line(ser, "SCREENSHOT_END")
            hexonly = text.replace("\n", "").replace("\r", "")
            if len(hexonly) != size * 2:
                # 长度不符多半是"两边行宽约定不一致"或串口被抢占丢了字节, 必须报错而不是硬解。
                raise RuntimeError(
                    f"HEX 帧长度异常: 期望 {size * 2} 个 hex 字符, 实际收到 {len(hexonly)} 个。\n"
                    f"  常见原因: ① 固件与脚本的 K_HEX_ROW_BYTES 不一致(固件 constexpr kHexRowBytes=64);\n"
                    f"            ② 串口被 PlatformIO/VSCode 监视器截走字节。请关闭监视器后重试。")
            fb = bytes.fromhex(hexonly)
            _save(fb, out, rotate, f"帧缓冲(hex, ndisp={ndisp},nrend={nrend})", flip_h,
                  panel, width, height)
        else:
            start = read_until_line(ser, "SCREENSHOT_START:")
            parts = start.split(":")
            size = int(parts[1])
            ndisp = parts[2] if len(parts) > 2 else "?"
            nrend = parts[3] if len(parts) > 3 else "?"
            print(f"[3/5] 收到 SCREENSHOT_START, size={size} (显示层非白={ndisp}, 渲染层非白={nrend})")
            if ndisp == "0" and nrend == "0":
                print("       [提示] 两个非白计数都是 0 —— 此刻帧缓冲可能真的是空白。")
            print(f"[4/5] 接收 {size} 字节裸帧缓冲(约需 5 秒) ...")
            fb = read_exact(ser, size)
            read_until_line(ser, "SCREENSHOT_END")
            _save(fb, out, rotate, f"帧缓冲(ndisp={ndisp},nrend={nrend})", flip_h,
                  panel, width, height)
        print("[5/5] 完成。")
    finally:
        ser.close()


def grab(port: str, baud: int, cmd: str, out: str, rotate: int,
         flip_h: bool = False, attempts: int = 3,
         panel: str = None, width: int = None, height: int = None):
    """带重试的抓屏入口。几何类错误(ConfigError/SystemExit)不重试 —— 重试也只会同样失败。"""
    last_err = None
    for attempt in range(1, attempts + 1):
        try:
            if attempt > 1:
                print(f"\n[retry {attempt}/{attempts}] 重试(等 2s 让 USB 稳定) ...")
                time.sleep(2)
            do_grab_once(port, baud, cmd, out, rotate, flip_h, panel, width, height)
            return
        except (SerialPortError, RuntimeError, OSError) as e:
            last_err = e
            print(f"[ERROR] 第 {attempt} 次失败: {e}")
    raise last_err


def poke_screen_on(port: str, baud: int):
    """发 CMD:SCREENON 强制点亮屏幕并请求重绘, 消除"屏断电节能 -> 抓到全白帧"。
    屏空闲断电后 display.begin() 把帧缓冲 memset 成全白; 若随后按键不触发重绘,
    渲染任务不会跑, 帧缓冲停留在全白 —— 表现为 ndisp=0/nrend=0 的空白图。
    CMD:SCREENON = screenPowerOn() + requestUpdate(), 已亮屏时幂等无副作用。
    """
    ser = PosixSerial(resolve_port(port), baud, timeout=1)
    try:
        ser.write(b"CMD:SCREENON\n")
    finally:
        ser.close()


def send_key_once(port: str, baud: int, key: str, timeout: float = 3.0, count: int = 1) -> bool:
    """发一次串口按键指令 CMD:KEY <key> [count], 并等待设备回显 KEY_OK / KEY_ERR。
    返回 True=成功(KEY_OK), False=失败(KEY_ERR)或超时。
    count(默认 1) —— [2026-10-21] 连按次数: >1 时固件在同一次唤醒内背靠背播 N 次,
        避免 N 次独立命令各自重初始化墨水屏面板(见 HalGPIO::injectButton 的 repeatCount)。
    """
    port_now = resolve_port(port)
    ser = PosixSerial(port_now, baud, timeout=timeout)
    try:
        ser.reset_input_buffer()
        tail = f" {count}" if count and count > 1 else ""
        ser.write(("CMD:KEY " + key + tail + "\n").encode("ascii"))
        deadline = time.time() + timeout
        while time.time() < deadline:
            line = ser.readline()
            if not line:
                continue
            text = line.decode("utf-8", "ignore").strip()
            if text.startswith("KEY_OK:"):
                print(f"       [OK] {text}")
                return True
            if text.startswith("KEY_ERR:"):
                print(f"       [ERR] {text}")
                return False
        print("       [ERR] 超时未收到 KEY_OK/KEY_ERR —— 固件可能尚未烧入 CMD:KEY 支持")
        return False
    finally:
        ser.close()


def send_key_hold_once(port: str, baud: int, key: str, hold_ms: int, timeout: float = 3.0) -> bool:
    """【作用】发一次"长按"按键指令 CMD:KEYHOLD <key> <hold_ms>, 并等待设备回显 KEY_OK/KEY_ERR。
    【入参】port/baud -- 串口; key -- 已归一化(含 u/d 互换)的短名(b/c/l/r/u/d/p);
            hold_ms -- 期望按住时长(毫秒, 与 wire 命令 CMD:KEYHOLD <key> <ms> 对齐);
            timeout -- 等待回显的最长秒数。
    【返回值】True = 收到 KEY_OK(固件已接受); False = 收到 KEY_ERR 或超时。
    【注意】当前固件尚未实现 CMD:KEYHOLD(本命令为占位 shell): 设备通常不回 KEY_OK,
            此时不致命, 仅打印提示 —— 等固件侧补上 injectButtonHold + getHeldTime 计入合成按住时长后,
            这条命令即可真正触发长按(如 TXT 阅读器长按确认键加书签)。
    """
    port_now = resolve_port(port)
    ser = PosixSerial(port_now, baud, timeout=timeout)
    try:
        ser.reset_input_buffer()
        ser.write(("CMD:KEYHOLD " + key + " " + str(int(hold_ms)) + "\n").encode("ascii"))
        deadline = time.time() + timeout
        while time.time() < deadline:
            line = ser.readline()
            if not line:
                continue
            text = line.decode("utf-8", "ignore").strip()
            if text.startswith("KEY_OK:"):
                print(f"       [OK] {text}")
                return True
            if text.startswith("KEY_ERR:"):
                print(f"       [ERR] {text}")
                return False
            # 其它日志行(设备自发)直接忽略, 不阻塞
        print("       [WARN] 超时未收到 KEY_OK/KEY_ERR —— 当前固件可能尚未实现 CMD:KEYHOLD(占位 shell)")
        return False
    finally:
        ser.close()


def _grab_after_key(port: str, baud: int, out: str, rotate: int,
                    flip_h: bool, idx=None,
                    panel: str = None, width: int = None, height: int = None,
                    cmd: str = "SCREENSHOT"):
    """【作用】按键之后抓一张屏的公共步骤: 先点亮屏幕, 再抓帧存盘。
    【入参】port/baud -- 串口; out -- 输出文件名; rotate -- 顺时针旋转角度;
            flip_h -- 是否水平翻转; idx -- 序号。**None = 不编号, 直接写 out**
            (用于"按完 N 次只抓一张"的场景); 给了数字则写成 <stem>_NN.png;
            panel/width/height -- 几何来源(透传, 见 resolve_geometry);
            cmd -- 抓屏命令("SCREENSHOT" 二进制 / "SCREENSHOT_HEX" 文本, 由 --hex 决定)。
    【返回值】无。
    """
    # 先强制点亮屏幕并请求重绘, 否则屏断电节能时可能抓到全白帧
    poke_screen_on(port, baud)
    time.sleep(0.4)  # 给上电 + display.begin() 一点时间
    if idx is None:
        path = out
    else:
        stem, ext = os.path.splitext(out)
        path = f"{stem}_{idx:02d}{ext or '.png'}"
    do_grab_once(port, baud, cmd, path, rotate, flip_h, panel, width, height)


def send_keys(port: str, baud: int, key: str, count: int, delay: float,
              shot: bool, out: str, rotate: int, flip_h: bool = False,
              shot_each: bool = False, confirm_last: bool = False,
              hold_ms: int = 0,
              panel: str = None, width: int = None, height: int = None,
              cmd: str = "SCREENSHOT"):
    """【作用】连发 N 次按键, 并按需抓屏。
    【入参】port/baud -- 串口; key -- 按键名(短名 b/c/l/r/u/d/p 或全称);
            count -- 连按次数; delay -- 每次按键后的等待秒数(须 > 墨水屏刷新耗时);
            shot      -- True: **全部按完之后**抓 1 张(写 out, 不加序号);
            shot_each -- True: **每次按键之后**各抓 1 张(写 out_01/out_02/...);
                         与 shot 互斥时优先本项(遍历界面用)。
            confirm_last -- True: 按完 --count 次 key 之后, **再补发一次 confirm(c) 键**,
                            然后才走 shot/shot-each 的"末次截图"。用于"翻 N 页后按确认进入"类操作。
            hold_ms    -- >0: 把每次按键改成"长按"形式(发 CMD:KEYHOLD <key> <ms>), 用于触发
                            长按语义(如 TXT 阅读器长按确认加书签)。0 = 普通短按(CMD:KEY)。
                            ⚠ 当前固件尚未实现 CMD:KEYHOLD, 该分支为占位, 需固件补支持后真生效。
            out/rotate/flip_h -- 抓屏输出参数;
            panel/width/height -- 几何来源(透传给抓屏, 见 resolve_geometry);
            cmd -- 抓屏命令("SCREENSHOT" 二进制 / "SCREENSHOT_HEX" 文本, 由 --hex 决定)。
    【返回值】无。
    """
    port_now = resolve_port(port)
    check_port_holders(port_now)
    # [2026-09-08] u/d 互换: 命令行语义(u=上)与固件下发值分离 —— 这里算出真正要发的短名 wire,
    #   后面所有发送与日志都用它, 避免"日志写 u、实际发 d"造成排查困惑。
    wire = resolve_key(key)
    if shot_each:
        mode = "每次按键后各抓一张(out_01/_02/...)"
    elif shot:
        mode = f"全部 {count} 次按完后抓一张({out})"
    else:
        mode = "不抓屏"
    if confirm_last:
        mode += "  + 末次补按 confirm(c)"
    if hold_ms > 0:
        mode += f"  [长按 {hold_ms}ms / CMD:KEYHOLD]"
    print(f"[key] 端口 {port_now}  按键 '{key}' x{count}  间隔 {delay}s  {mode}")
    if wire != key:
        print(f"       [u/d 互换] 命令行 '{key}' -> 实际下发 CMD:KEY {wire}")
    if not (shot or shot_each):
        print("       [提示] 想看按键后的界面: 加 --shot(按完抓 1 张) 或 --shot-each(每次各抓 1 张)。")

    ok = 0
    if hold_ms == 0 and not shot_each:
        # [2026-10-21] 快速路径: 固件已支持 CMD:KEY <key> <count> 一次连按 N 次(同一次唤醒内背靠背播放,
        #   避免 N 次独立命令各自唤醒 / 重初始化墨水屏面板 —— 直接削减"逐页翻书"的面板反复上下电开销)。
        #   仅短按、且不需要"每次各抓一张"时走这条路; hold_ms / shot_each 仍需逐次路径(见 else 分支)。
        print(f"[key] CMD:KEY {wire} {count}  (固件连按, 单次唤醒内 x{count})")
        if send_key_once(port_now, baud, wire, count=count):
            ok = count
        time.sleep(delay * count)  # 等全部 N 次播放完(每次按键 ≈ 墨水屏刷新耗时, 与 delay 同量级)
    else:
        for i in range(1, count + 1):
            if hold_ms > 0:
                print(f"[key {i}/{count}] CMD:KEYHOLD {wire} {hold_ms}")
                if send_key_hold_once(port_now, baud, wire, hold_ms):
                    ok += 1
            else:
                print(f"[key {i}/{count}] CMD:KEY {wire}")
                if send_key_once(port_now, baud, wire):
                    ok += 1
            if shot_each:
                time.sleep(delay)  # 等墨水屏刷新完再抓, 否则抓到上一帧
                _grab_after_key(port_now, baud, out, rotate, flip_h, idx=i,
                                panel=panel, width=width, height=height, cmd=cmd)
            elif i < count:
                time.sleep(delay)  # 最后一次的等待统一放到抓屏前, 避免多等一遍
    if confirm_last:
        # 主序列按完后再补一次 confirm(c), 然后才抓"末次截图"。
        # 注意: 上一个 key 的合成序列(按下 + SYNTH_HOLD_UPDATES 次 hold + 释放)可能还在播放,
        # 此刻下发 confirm 会被固件以 "busy" 拒绝(见 HalGPIO::injectButton)。
        # 故此处忙则重试, 直到设备接受或超时。
        print("[key +1] CMD:KEY c  (--confirm-last)")
        _sent = False
        for attempt in range(1, 11):
            if send_key_once(port_now, baud, "c"):
                _sent = True
                break
            print(f"       [重试 {attempt}/10] 设备忙, 等 0.4s 再发 confirm")
            time.sleep(0.4)
        if not _sent:
            print("       [警告] confirm(c) 10 次重试仍未成功, 直接抓当前屏")
        time.sleep(delay)  # 等 confirm 触发的界面渲染完
    if shot and not shot_each:
        time.sleep(delay)  # 等最后一次按键的界面渲染完
        _grab_after_key(port_now, baud, out, rotate, flip_h, idx=None,
                        panel=panel, width=width, height=height, cmd=cmd)
    print(f"[key] 完成: 成功 {ok}/{count}")


def rotate_existing_png(path: str, deg: int, out: str = None):
    """离线旋转一张已有的截图(不连设备)。"""
    w, h, px = decode_1bit_png(path)
    if deg:
        px = rotate_pixels(px, deg)
        h, w = len(px), len(px[0]) if len(px) else 0
    if out is None:
        stem, ext = os.path.splitext(path)
        out = f"{stem}_r{deg}{ext or '.png'}"
    with open(out, "wb") as f:
        f.write(build_png(w, h, px))
    print(f"[OK] {os.path.abspath(path)} --顺时针 {deg}°--> {os.path.abspath(out)} ({w}x{h})")


def _save(fb: bytes, path: str, rotate: int, label: str, flip_h: bool = False,
          panel: str = None, width: int = None, height: int = None):
    """【作用】把一帧裸帧缓冲解码 -> 旋转/翻转 -> 存成 1-bit PNG。
    【入参】fb/path/rotate/label/flip_h 见各调用处; panel/width/height -- 几何来源, 交给
            resolve_geometry 决定按多大解这一帧(见该函数说明)。
    """
    w, h = resolve_geometry(len(fb), panel, width, height)
    px = framebuffer_to_pixels(fb, w, h)
    if rotate:
        px = rotate_pixels(px, rotate)
    if flip_h:
        px = flip_horizontal(px)
    h = len(px)
    w = len(px[0]) if h else 0
    png = build_png(w, h, px)
    with open(path, "wb") as f:
        f.write(png)
    print(f"[OK] {label} -> {os.path.abspath(path)} ({w}x{h}, {len(png)} bytes)")


def ping(port: str, baud: int):
    """仅验证双向通信: 发 CMD:SER, 打印设备回显。"""
    port = resolve_port(port)
    print(f"[ping] 打开 {port} (baud={baud}), 发 CMD:SER, 读取 6 秒回显:")
    check_port_holders(port)
    try:
        ser = PosixSerial(port, baud, timeout=6)
    except SerialPortError as e:
        print(f"[ping] 打开失败: {e}")
        return
    ser.reset_input_buffer()
    ser.write(b"CMD:SER\n")  # 关键: 真的要发, 否则只能看到设备自发日志, 验证不了 PC->设备 方向
    got = 0
    deadline = time.time() + 6
    while time.time() < deadline:
        line = ser.readline()
        if not line:
            continue
        text = line.decode("utf-8", "ignore").strip()
        if text:
            got += 1
            print(f"  > {text}")
    ser.close()
    if got == 0:
        print("[ping] 6 秒内无任何回显 —— 设备未响应。")
        print("[ping] 排查: ① 串口被其它程序占用; ② 设备深睡(按电源键); ③ 波特率/数据线。")
    else:
        print(f"[ping] 共 {got} 行回显。看到 'cmd:CMD:SER' 即双向通信正常。")


def main():
    ap = argparse.ArgumentParser(description="ESP e-ink USB 串口截图+按键工具(纯 POSIX, 免 pyserial)")
    ap.add_argument("--port", default="/dev/cu.usbmodem1401", help="串口设备路径(不存在则自动扫描 /dev/cu.usb*)")
    ap.add_argument("--baud", type=int, default=115200, help="波特率(默认 115200)")
    ap.add_argument("--cmd", default="SCREENSHOT",
                    choices=["SCREENSHOT", "SCREENSHOT_HEX", "SCREENSHOT_DIFF"],
                    help="抓屏指令(SCREENSHOT=二进制, 快; SCREENSHOT_HEX=HEX 文本, 串口监视器里不刷乱码)")
    ap.add_argument("--hex", action="store_true",
                    help="等价于 --cmd SCREENSHOT_HEX: 帧以 ASCII 十六进制文本回传(约慢一倍), "
                         "用于开着串口监视器时不让它刷一屏二进制乱码")
    ap.add_argument("--out", default="shot.png", help="输出 PNG 文件名")
    ap.add_argument("--rotate", type=int, default=90, choices=[0, 90, 180, 270],
                    help="顺时针旋转角度(默认 90, 因物理屏 = 帧缓冲 rot90CW; 传 0 看原始横置)")
    # —— 面板几何 ——
    # 历史坑(2026-09-03): 原脚本把 768x552 写死, 拿去抓 4.2"(800x480)时帧缓冲只有 48000 字节,
    #   按 552 行索引在第 500 行就越界 -> 裸 IndexError。改为: 默认 auto, 按设备上报的字节数
    #   自动匹配 PANEL_PRESETS, 两种屏共用一套脚本; 也可显式 --panel / --width/--height 指定。
    ap.add_argument("--panel", default=DEFAULT_PANEL,
                    choices=list(PANEL_PRESETS) + ["auto"],
                    help=f"面板几何预设(默认 {DEFAULT_PANEL}; auto=按设备上报字节数自动匹配, 换屏不用改命令)")
    ap.add_argument("--width", type=int, default=None,
                    help="手工指定【帧缓冲】宽(像素, 8 的倍数); 必须与 --height 同时给")
    ap.add_argument("--height", type=int, default=None,
                    help="手工指定【帧缓冲】高(像素); 必须与 --width 同时给")
    # 互斥组: 修掉"--no-flip-h 默认 True 导致 --flip-h 永远失效"的坑(两者曾同时为 True)。
    flip_group = ap.add_mutually_exclusive_group()
    flip_group.add_argument("--flip-h", dest="flip_h", action="store_true", default=False,
                            help="水平翻转(左右镜像, 默认关闭)")
    flip_group.add_argument("--no-flip-h", dest="flip_h", action="store_false",
                            help="关闭水平翻转(默认, 与 --rotate 90 搭配即正确方向)")
    ap.add_argument("--rotate-png", metavar="PNG",
                    help="不连设备, 只把已有截图按角度重导一张(加 _r<deg> 后缀)")
    # 短名 + 全称都收: 短名给日常敲, 全称兼容尚未重刷的旧固件(旧固件只认全称)。
    ap.add_argument("--key", choices=sorted(set(KEY_NAMES) | set(KEY_ALIASES)), metavar="NAME",
                    help="发按键: b=back c=confirm l=left r=right u=up d=down p=power (全称亦可)")
    ap.add_argument("--count", type=int, default=1, help="--key 连发次数(默认 1)")
    ap.add_argument("--delay", type=float, default=0.8,
                    help="--key 每次按键后等待秒数(默认 0.8, 必须 > 墨水屏刷新耗时)")
    ap.add_argument("--shot", action="store_true",
                    help="配合 --key: 【按完 --count 次之后】抓 1 张屏(写入 --out, 不加序号)")
    ap.add_argument("--shot-each", action="store_true",
                    help="配合 --key: 【每次按键之后】各抓 1 张屏(写入 out_01/out_02/..., 遍历界面用)")
    ap.add_argument("-c", "--confirm-last", action="store_true",
                    help="配合 --key: 按完 --count 次 key 之后, 再补发一次 confirm(c) 键, 然后才截图")
    ap.add_argument("--hold", type=int, default=None, metavar="MS",
                    help="长按指定键 MS 毫秒(发 CMD:KEYHOLD <key> <ms>): 触发长按语义(如 TXT 阅读器长按确认加书签)。"
                         "不给 --key 时默认确认键 c。当前固件尚未实现 CMD:KEYHOLD(占位 shell), 需固件补支持后真生效。")
    ap.add_argument("--ping", action="store_true", help="仅验证双向通信, 不传大帧")
    args = ap.parse_args()

    # --width/--height 必须成对: 只给一个是典型的"照抄示例"手误, 静默忽略会退回 auto 让人困惑。
    if bool(args.width) ^ bool(args.height):
        ap.error("--width 与 --height 必须同时给出, 或都不给(交给 --panel / auto 自动匹配)")

    if args.ping:
        ping(args.port, args.baud)
        return
    if args.rotate_png:
        rotate_existing_png(args.rotate_png, args.rotate)
        return
    flip_h = args.flip_h
    # --hex 是 "--cmd SCREENSHOT_HEX" 的快捷写法; 两者都给时以 --hex 为准(语义一致, 不冲突)。
    cmd = "SCREENSHOT_HEX" if args.hex else args.cmd
    if args.key or (args.hold is not None):
        # 【按原样下发, 不做别名归一化】—— 这是有意兼容设计:
        #   新固件(main.cpp 已改)短名/全称都认; 尚未重刷的旧固件只认全称。
        #   原样下发 => 敲全称在两种固件上都能用; 敲短名只在重刷后可用(旧固件会回 KEY_ERR 提示)。
        # 仅给 --hold 时默认确认键 c(长按确认是 TXT 阅读器加书签的主路径)。
        key = args.key if args.key else "c"
        send_keys(args.port, args.baud, key,
                  args.count, args.delay, args.shot, args.out, args.rotate, flip_h,
                  shot_each=args.shot_each, confirm_last=args.confirm_last,
                  hold_ms=args.hold if args.hold is not None else 0,
                  panel=args.panel, width=args.width, height=args.height, cmd=cmd)
        return
    grab(args.port, args.baud, cmd, args.out, args.rotate, flip_h,
         panel=args.panel, width=args.width, height=args.height)


if __name__ == "__main__":
    main()
