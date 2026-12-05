#!/usr/bin/env python3
"""
通过串口 RTS 线给 ESP32-S3 设备发硬件复位脉冲。
- 不烧录、不依赖固件（纯 GPIO 控制，与 pio 烧录后 "Hard resetting via RTS pin" 同一机制）
- 自动探测 /dev/cu.usbmodem* 端口；也可手动指定：python3 device_reboot.py /dev/cu.xxx
"""
import sys, time, glob

try:
    import serial
except ImportError:
    sys.exit("请先安装 pyserial: pip3 install pyserial")


def find_port():
    ports = glob.glob("/dev/cu.usbmodem*") + glob.glob("/dev/cu.usbserial*")
    return ports[0] if ports else None


def reboot(port):
    ser = serial.Serial(port, 115200)
    ser.setDTR(True)    # 关键：保持 GPIO0 不被拉低，避免误进下载模式
    ser.setRTS(False)   # RTS 拉低 → EN 脚经电容收到复位脉冲
    time.sleep(0.1)     # 维持低电平 100ms，确保复位生效
    ser.setRTS(True)    # 释放 RTS → EN 升高 → 设备重新启动
    time.sleep(0.2)
    ser.close()
    print(f"✓ 已向 {port} 发送硬件复位脉冲，设备正在重启")


if __name__ == "__main__":
    port = sys.argv[1] if len(sys.argv) > 1 else find_port()
    if not port:
        sys.exit("未找到 ESP 串口设备，请接上 Type-C 或手动指定端口: python3 device_reboot.py /dev/cu.xxx")
    reboot(port)
