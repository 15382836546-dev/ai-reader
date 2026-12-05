#!/usr/bin/env python3
"""ESP e-ink 串口【通用命令口】——向固件的 main.cpp 发任意 CMD:xxx 指令并看回显。

【职责边界】
  本脚本只做"发命令 + 看回显"这一件事, 与抓屏工具 screen.py 互不依赖。
  需要截图请用 screen.py; 需要发命令(点亮屏幕/模拟按键/看任务栈/扫 I2C...)用本脚本。

【设备端协议】(固件 src/main.cpp:1051-1062)
  loop() 里逐行读 USB CDC(= logSerial = Serial, 115200):
      if (line.startsWith("CMD:")) { String cmd = line.substring(4); cmd.trim(); handleSerialCmd(cmd); }
  所以: **一行一条指令, 必须以 "CMD:" 开头, 以 \\n 结尾**。设备会 trim 掉首尾空格。

【用法】
  python3 cmd.py SCREENON                 # 点亮屏幕(上电 + 重绘)
  python3 cmd.py SCREENOFF                # 断屏供电
  python3 cmd.py "KEY c"                  # 按确认键(c=confirm)
  python3 cmd.py "KEY l" --count 3        # 连按 3 次左键
  python3 cmd.py THREAD --watch 5         # 打印任务列表(慢命令加大 --watch)
  python3 cmd.py SER                      # 读设备序列号
  python3 cmd.py --list                   # 列出固件支持的命令清单(不连设备)
  python3 cmd.py SCREENSHOT --raw         # 强制收二进制(默认会被拦截, 见下)

【二进制响应防护】
  SCREENSHOT / SCREENSHOT_DIFF / PULL / SD 回的是**裸二进制流**(帧缓冲/打包文件),
  用本脚本会吐一屏乱码。默认直接拦下并提示改用 screen.py; 确实要收就加 --raw。

【按键名】(CMD:KEY 的参数, 短名/全称固件都认)
  b=back  c=confirm  l=left  r=right  u=up  d=down  p=power

【前提】
  1. USB 数据线(不是纯充电线), 设备已唤醒(深睡时 USB 会整个从总线消失)。
  2. **必须独占串口**: 关掉 PlatformIO / VSCode 串口监视器, 否则字节流被截走。
  3. 纯 POSIX 实现(termios/os.read/select), 不依赖 pyserial;
     不触碰 DTR/RTS(避免 ESP32 复位), 并关闭 HUPCL / CRTSCTS。
"""

import argparse
import errno
import os
import select
import sys
import termios
import time

DEFAULT_PORT = "/dev/cu.usbmodem1301"
DEFAULT_BAUD = 115200

# 回二进制裸流的命令 —— 用本脚本收会吐乱码, 默认拦下
BINARY_RESPONSE_CMDS = {"SCREENSHOT", "SCREENSHOT_DIFF", "PULL", "SD", "BATDUMP"}

# 固件 handleSerialCmd() 支持的命令清单(供 --list 用)。
# 权威来源永远是 src/main.cpp 里 grep 'else if (cmd ', 改固件后请同步这里。
CMD_CATALOG = [
    ("屏幕", "SCREENON / SCREENOFF", "手动上电重绘 / 断屏供电(验证电源脚 GPIO12)"),
    ("屏幕", "SCREENSHOT / SCREENSHOT_DIFF", "抓屏(回二进制裸流, 用 screen.py)"),
    ("按键", "KEY <b|c|l|r|u|d|p>", "合成按键: back/confirm/left/right/up/down/power"),
    ("电源", "SLEEP / BOOT", "进入深睡 / 回开机页"),
    ("导航", "ACT / ACT2", "跳设置页 / 备用跳转"),
    ("导航", "VR", "进扫码传输页"),
    ("导航", "MIC", "进麦克风测试页(GPIO1 采样 5s 存 WAV)"),
    ("导航", "WEB", "自动连已存 Wi-Fi 并启动 WebServer"),
    ("导航", "FINISH", "弹栈返回上一页"),
    ("诊断", "SER", "读设备序列号(MAC), 常用来验证双向通信"),
    ("诊断", "THREAD", "打印 FreeRTOS 任务表(栈高水位)"),
    ("诊断", "I2C / I2CX", "扫已知引脚 I2C / 全引脚暴力扫 I2C"),
    ("诊断", "ACCEL", "读 MXC6655XA 三轴加速度计"),
    ("诊断", "SD", "树形列出 /cloud(回裸流, 用 screen.py)"),
    ("诊断", "NET", "Wi-Fi 连接自测"),
    ("诊断", "ST / ST2", "状态打印"),
    ("诊断", "SET", "打印当前设置"),
    ("电池", "BATSTART / BATSTOP", "开始 / 停止电池日志离线收集"),
]


class SerialPortError(RuntimeError):
    """串口层异常(无法打开 / 设备断开)。"""


class PosixSerial:
    """纯 POSIX 串口: 不触发 DTR/RTS 复位, 带 readline 回推缓冲。

    回推缓冲是必须的: os.read 每次按块(4096)读, 读到某一行时会把换行符之后的
    字节一并读进来; 若只取字符串、丢弃多读的部分, 后续数据就永久丢失。
    """

    def __init__(self, port, baud=DEFAULT_BAUD, timeout=2.0):
        self.port = port
        self.timeout = float(timeout)
        self._rxbuf = b""
        try:
            self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        except OSError as e:
            raise SerialPortError(f"无法打开 {port}: {e}")
        self._configure(baud)

    def _configure(self, baud):
        """【作用】把串口配成 raw 模式, 并关掉会导致 ESP32 复位的握手/挂断行为。
        【入参】baud -- 波特率(115200)。
        【返回值】无。
        """
        speed = getattr(termios, f"B{baud}")
        attrs = termios.tcgetattr(self.fd)
        attrs[0] = 0                                               # iflag
        attrs[1] = 0                                               # oflag
        attrs[2] = (termios.CS8 | termios.CREAD | termios.CLOCAL)  # cflag: 8N1
        attrs[2] &= ~termios.HUPCL                                 # 关挂断拉低 DTR, 防复位
        attrs[2] &= ~termios.CRTSCTS                               # 关硬件流控
        attrs[3] = 0                                               # lflag: raw
        attrs[4] = speed
        attrs[5] = speed
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
        termios.tcflush(self.fd, termios.TCIFLUSH)

    def _wait_readable(self, deadline, max_wait=0.2):
        """【作用】用 select 等到串口可读或超时。
        【入参】deadline -- 绝对超时点(time.time()); max_wait -- 单次 select 最长秒数
                (切小块是为了能周期性检查 deadline, 避免卡在 select 里不返回)。
        【返回值】True = 可读(应立刻 os.read); False = 超时或 select 被中断。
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
        """【作用】尝试从串口读一批字节追加进回推缓冲。
        【入参】deadline -- 绝对超时点。
        【返回值】True = 读到了数据; False = 这次没读到(尚未超时, 调用方应重试)。
        """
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
                                   "①USB被拔出; ②设备进入深睡; ③数据线是纯充电线。")
        self._rxbuf += chunk
        return True

    def readline(self):
        """【作用】读一行(含换行符)。换行符之后的字节留在回推缓冲, 绝不丢弃。
        【入参】无。
        【返回值】bytes; 超时返回 b""。
        """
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
        self._rxbuf = self._rxbuf[idx + 1:]
        return line

    def write(self, data):
        """【作用】向串口写字节。
        【入参】data -- bytes。
        【返回值】写入的字节数。
        """
        return os.write(self.fd, data)

    def reset_input_buffer(self):
        """【作用】丢弃已收到但还没被读走的字节, 避免上一条命令的残留混进回显。"""
        self._rxbuf = b""
        termios.tcflush(self.fd, termios.TCIFLUSH)

    def close(self):
        try:
            os.close(self.fd)
        except Exception:
            pass


def resolve_port(preferred: str) -> str:
    """【作用】若首选端口不存在, 自动扫描 /dev/cu.usb* 选一个候选。
    【入参】preferred -- 期望的端口路径。
    【返回值】可用的端口路径。
    """
    import glob
    if os.path.exists(preferred):
        return preferred
    candidates = sorted(glob.glob("/dev/cu.usb*"))
    if not candidates:
        raise SystemExit(
            f"[ERROR] 端口 {preferred} 不存在, 且 /dev/cu.usb* 下无任何串口设备。\n"
            f"        请确认: ① USB 已连接; ② 设备已唤醒(按电源键, 深睡时 USB 会断电消失);\n"
            f"        ③ 数据线支持数据传输(不是纯充电线)。")
    print(f"[提示] {preferred} 不存在, 自动改用 {candidates[0]}")
    return candidates[0]


def check_port_holders(port: str):
    """【作用】用 lsof 检查是否有别的进程占着串口, 有则告警(多半是串口监视器)。
    【入参】port -- 串口路径。
    【返回值】无。仅打印告警。
    """
    me = os.getpid()
    try:
        with os.popen(f"lsof -F pfn -t {port} 2>/dev/null") as pipe:
            out = pipe.read()
    except Exception:
        return
    pids = set()
    for line in out.splitlines():
        if not line:
            continue
        tag, val = line[0], line[1:]
        if tag == "p":
            try:
                pids.add(int(val))
            except ValueError:
                pass
    pids.discard(me)
    if pids:
        print(f"[WARN] 检测到其它进程正在占用 {port}: PID {sorted(pids)}")
        print("       极可能是 PlatformIO / VSCode 串口监视器 —— 它会截走字节流, 请先关闭。")


def send_once(ser: PosixSerial, cmd: str) -> None:
    """【作用】发一条 CMD 指令。
    【入参】ser -- 已打开的串口; cmd -- 命令词(可自带 "CMD:" 前缀, 内部会去重)。
    【返回值】无。
    """
    full = cmd if cmd.upper().startswith("CMD:") else "CMD:" + cmd
    ser.write((full + "\n").encode("utf-8"))


def run(port: str, baud: int, cmd: str, watch: float, count: int,
        delay: float, raw: bool):
    """【作用】主流程: 打开串口 -> 发命令 -> 按秒数读回显并逐行打印。
    【入参】port  -- 串口路径; baud -- 波特率; cmd -- 命令词。
            watch -- 最后一条命令发完后继续读回显的秒数。
            count -- 重复发送次数(连按按键用); delay -- 每次之间的间隔秒数。
            raw   -- True 则允许收二进制响应(默认拦截)。
    【返回值】无。结果直接打印。
    """
    verb = cmd.split()[0].upper() if cmd.split() else cmd.upper()
    if verb in BINARY_RESPONSE_CMDS and not raw:
        print(f"[拦截] {verb} 的响应是二进制裸流, 用本脚本会吐一屏乱码。")
        print(f"       抓屏请改用 screen.py; 确实要用本脚本收, 加 --raw。")
        return

    port_now = resolve_port(port)
    print(f"[cmd] {port_now} (baud={baud}) -> CMD:{cmd}"
          + (f"  x{count}" if count > 1 else ""))
    check_port_holders(port_now)
    try:
        ser = PosixSerial(port_now, baud, timeout=max(1.0, min(watch, 5.0)))
    except SerialPortError as e:
        print(f"[cmd] 打开失败: {e}")
        return

    try:
        ser.reset_input_buffer()
        for i in range(1, count + 1):
            if count > 1:
                print(f"--- 第 {i}/{count} 次 ---")
            send_once(ser, cmd)
            if i < count:
                time.sleep(delay)
        print(f"[cmd] 已发送, 读取 {watch}s 回显(设备周期性 MEM/BAT 日志也会一并打印):")

        got = 0
        deadline = time.time() + watch
        while time.time() < deadline:
            line = ser.readline()
            if not line:
                continue
            text = line.decode("utf-8", "ignore").strip()
            if text:
                got += 1
                print(f"  > {text}")
        if got == 0:
            print(f"[cmd] {watch}s 内无回显。排查: ① 串口被占用; ② 设备深睡(按电源键); "
                  f"③ 命令名不被支持(python3 cmd.py --list 看清单)。")
    finally:
        ser.close()


def print_catalog():
    """【作用】打印固件支持的命令清单(不连设备)。
    【入参】无。
    【返回值】无。
    """
    print("固件支持的 CMD 命令(权威来源: src/main.cpp 的 handleSerialCmd()):\n")
    cur = None
    for group, name, desc in CMD_CATALOG:
        if group != cur:
            print(f"  [{group}]")
            cur = group
        print(f"    {name:<34} {desc}")
    print("\n按键名: b=back  c=confirm  l=left  r=right  u=up  d=down  p=power")
    print("注意  : SCREENSHOT / SCREENSHOT_DIFF / PULL / SD / BATDUMP 回的是二进制裸流，"
          "请改用 screen.py。")


def main():
    ap = argparse.ArgumentParser(
        description="ESP e-ink 串口通用命令口: 向 main.cpp 发任意 CMD:xxx 并看回显")
    ap.add_argument("cmd", nargs="?",
                    help='命令词(不用带 CMD: 前缀), 例: SCREENON / "KEY c" / THREAD')
    ap.add_argument("--port", default=DEFAULT_PORT, help=f"串口路径(默认 {DEFAULT_PORT})")
    ap.add_argument("--baud", type=int, default=DEFAULT_BAUD, help=f"波特率(默认 {DEFAULT_BAUD})")
    ap.add_argument("--watch", type=float, default=3.0,
                    help="发完后读取回显的秒数(默认 3; 慢命令如 THREAD/NET/WEB 加大)")
    ap.add_argument("--count", type=int, default=1, help="重复发送次数(连按按键用, 默认 1)")
    ap.add_argument("--delay", type=float, default=0.8,
                    help="--count 每次之间的间隔秒数(默认 0.8, 需 > 墨水屏刷新耗时)")
    ap.add_argument("--raw", action="store_true", help="允许收二进制响应(默认拦截)")
    ap.add_argument("--list", action="store_true", help="只列出支持的命令清单, 不连设备")
    args = ap.parse_args()

    if args.list:
        print_catalog()
        return
    if not args.cmd:
        ap.error("缺少命令词。示例: python3 cmd.py SCREENON   /   python3 cmd.py --list")

    run(args.port, args.baud, args.cmd.strip(), args.watch,
        args.count, args.delay, args.raw)


if __name__ == "__main__":
    main()
