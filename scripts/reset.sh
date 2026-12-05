#!/bin/sh
# toReset.sh —— 通过串口发 CMD:REST, 让设备做【静默重启回主页】(silentRestart:
#   跳过开机动画, ESP.restart() 软复位, 保留 RTC_NOINIT, 整理 DRAM 堆碎片)。
#   等价于固件内部低堆兜底用的 silentRestart(); 重启后直达主页, 不重播开机动画。
#
# 与另外两个复位手段的区别(按需选):
#   - 本脚本 (CMD:REST)         : 软复位 + 静默(无开机动画) + 整理堆碎片, 回主页。
#   - CMD:RESTART (screen.py 暂未暴露): 软复位, 但会重播开机动画。
#   - device_reboot.py (RTS 拉 EN 脚): 硬件硬复位, 整片冷启动, 不静默。
#
# 用法: sh toReset.sh [端口]
#   端口: 可选。不填 = 自动探测 /dev/cu.usbmodem* 与 /dev/cu.usbserial*。
#         也支持环境变量: PORT=/dev/cu.xxx sh toReset.sh
#
# 回显: 收到固件回显 REST_OK 即判定指令已被接收; 设备随后约 1~2s 内软重启完成。
#   想看重启后的启动日志, 另开一个串口监视器即可。
#
# 注: 早期脚本没有 cd, 必须在 scripts/ 下才能跑; 现已补上, 任意目录可调用。
# 依赖: pyserial (pip3 install pyserial)。macOS 的 cu.usbmodem 自动探测。

cd "$(dirname "$0")" || exit 1   # 切到脚本自身目录, 便于在任意位置调用

PORT="${1:-${PORT:-}}"           # $1 > 环境变量 PORT > 留空(交给脚本自动探测)
export PORT

exec python3 - <<'PY'
import sys, time, glob, os

try:
    import serial
except ImportError:
    sys.exit("请先安装 pyserial: pip3 install pyserial")


def find_port():
    # 作用: 自动探测 macOS 上的 ESP USB 串口, 返回第一个匹配设备。
    # 入参: 无。
    # 返回值: 设备路径字符串, 找不到返回 None。
    ports = glob.glob("/dev/cu.usbmodem*") + glob.glob("/dev/cu.usbserial*")
    return ports[0] if ports else None


def open_safe(port):
    # 作用: 打开串口并配置为"正常运行"电平, 避免误触发复位/下载模式。
    # 入参: port —— 设备路径。
    # 返回值: 已配置好的 serial.Serial 对象。
    #   电平依据 device_reboot.py 的实测: DTR=True 拉高 GPIO0(不进下载模式),
    #   RTS=False 拉高 EN(正常运行, 不复位)。
    ser = serial.Serial(port, 115200, timeout=3, dsrdtr=False, rtscts=False)
    ser.setDTR(True)    # GPIO0 拉高: 即便有瞬间脉冲也不进下载模式
    ser.setRTS(False)   # EN 拉高: 设备保持运行, 不复位
    time.sleep(0.05)
    ser.reset_input_buffer()
    return ser


port = os.environ.get("PORT") or find_port()
if not port:
    sys.exit("未找到 ESP 串口设备, 请接上 Type-C 或手动指定端口: sh toReset.sh /dev/cu.xxx")

try:
    ser = open_safe(port)
except Exception as e:
    sys.exit(f"打开串口失败 {port}: {e}")

# 作用: 下发"静默重启"命令。固件 handleSerialCmd 收到 CMD:REST 后写 REST_OK 再 silentRestart()(ESP.restart 不返回)。
#   命令词后的 '\n' 是固件的行结束符(logSerial.readStringUntil('\n'))。
ser.write(b"CMD:REST\n")
print(f"[toReset] 已向 {port} 发送 CMD:REST (静默重启回主页)")

# 作用: 等待固件回显 REST_OK, 确认指令已被接收(最多 3s)。
#   收到后立即判定成功; 设备随后软重启, 后续串口可能断连/刷乱码, 不必继续读。
deadline = time.time() + 3.0
got_ok = False
while time.time() < deadline:
    try:
        line = ser.readline().decode("utf-8", "replace").strip()
    except Exception:
        break
    if line:
        print(f"  固件回显: {line}")
        if "REST_OK" in line:
            got_ok = True
            break

ser.close()

if got_ok:
    print("[toReset] ✓ 指令已接收, 设备正在静默重启 (约 1~2s 后回到主页)")
else:
    print("[toReset] ⚠ 3s 内未收到 REST_OK:")
    print("   - 确认固件已烧入 CMD:REST 支持 (src/main.cpp handleSerialCmd, 'REST' 分支)")
    print("   - 或设备当前不在可接收串口命令的活动态")
    print("   - 想要硬复位(冷启动)可改用: python3 device_reboot.py " + port)
PY
