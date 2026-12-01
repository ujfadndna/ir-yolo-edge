#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把 boot.scr 写进 QSPI 0xD20000 脚本槽（distro boot 第一优先），实现掉电自主引导。
ATK U-Boot 无 saveenv（已实测 Unknown command），QSPI 脚本槽是官方设计的持久化路径。
流程：reboot → Zynq> → env save 试探 → TFTP boot.scr → sf erase/write → source 现场验证 →
      reset 走真实上电路径 → 被动等待自动引导进 Linux → 报告。
用法: SERIAL_PORT=COM12 SERVER_IP=<PC ip> python deploy/uboot_qspi_script.py
"""
import os
import socket
import sys
import threading
import time

sys.path.insert(0, "deploy")
from serial_cmd import open_port, login, drain
from reset_boot import cap, ensure_tftp, wait_prompt

SCR_ADDR = 0x20000       # scriptaddr，bootcmd_qspi 的 sf read 目标一致
QSPI_OFF = 0xD20000
QSPI_LEN = 0x20000
SCRIPT_FILE = "build/boot.scr"
SCRIPT_SIZE = os.path.getsize(SCRIPT_FILE)


def detect_server_ip():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("192.168.1.1", 80))
        return s.getsockname()[0]
    except OSError:
        return "192.168.1.3"
    finally:
        s.close()


def slow(s, cmd, secs=2.5):
    s.reset_input_buffer()
    s.write(cmd.encode() + b"\n")
    time.sleep(secs)
    return s.read(65536).decode("utf-8", "replace")


def passive_wait_login(s, timeout=90):
    """被动等待自动引导（不发任何字符——回车会打断 autoboot 倒计时）"""
    t0 = time.time()
    buf = ""
    while time.time() - t0 < timeout:
        time.sleep(0.5)
        buf += cap(s)
        if "root@" in buf[-200:]:
            return True, buf
        if "Kernel panic" in buf:
            return False, buf
    return False, buf


def main():
    server_ip = os.environ.get("SERVER_IP") or detect_server_ip()
    print("SERVER_IP=%s SCRIPT=%s size=%d" % (server_ip, SCRIPT_FILE, SCRIPT_SIZE))
    ensure_tftp()
    s = open_port()
    time.sleep(0.5)

    print("== 1/6 到 U-Boot ==")
    s.write(b"reboot\n")
    ok, buf = wait_prompt(s, 120)
    print("PROMPT_OK" if ok else "PROMPT_TIMEOUT")
    if not ok:
        print(buf[-300:])
        return 2

    print("== 2/6 env save 试探（ATK 无 saveenv 预期失败，走 QSPI 脚本槽）==")
    print(slow(s, "env save", 2.0)[-160:])

    print("== 3/6 U-Boot 网络 + TFTP boot.scr ==")
    print(slow(s, "setenv ipaddr 192.168.1.100", 1.0)[-60:])
    print(slow(s, "setenv netmask 255.255.255.0", 1.0)[-60:])
    print(slow(s, "setenv serverip %s" % server_ip, 1.0)[-60:])
    out = slow(s, "tftpboot 0x%x boot.scr" % SCR_ADDR, 6.0)
    print("TFTP:", out[-200:])
    if "Bytes transferred" not in out:
        print("TFTP_FAIL")
        return 3

    print("== 4/6 sf 擦写 QSPI 脚本槽 ==")
    print(slow(s, "sf probe 0 0 0", 2.0)[-120:])
    out = slow(s, "sf erase 0x%x 0x%x" % (QSPI_OFF, QSPI_LEN), 3.0)
    print("ERASE:", out[-120:])
    out = slow(s, "sf write 0x%x 0x%x 0x%x" % (SCR_ADDR, QSPI_OFF, SCRIPT_SIZE), 3.0)
    print("WRITE:", out[-120:])
    if "OK" not in out:
        print("SF_WRITE_FAIL")
        return 4

    print("== 5/6 source 现场验证脚本镜像 ==")
    s.reset_input_buffer()
    s.write(b"sf read 0x%x 0x%x 0x%x\n" % (SCR_ADDR, QSPI_OFF, SCRIPT_SIZE))
    time.sleep(2.0)
    s.reset_input_buffer()
    s.write(b"source 0x%x\n" % SCR_ADDR)
    t0 = time.time()
    buf = ""
    while time.time() - t0 < 90:
        time.sleep(0.5)
        buf += cap(s)
        if "root@" in buf[-200:]:
            print("SOURCE_BOOT_LOGIN ✓（%.0fs）" % (time.time() - t0))
            break
        if "Kernel panic" in buf:
            print("PANIC")
            for l in buf.splitlines()[-20:]:
                print("|", l[:150])
            return 5
    else:
        print("SOURCE_TIMEOUT")
        for l in buf.splitlines()[-20:]:
            print("|", l[:150])
        return 5

    print("== 6/6 真实上电等价验证：reset → distro 扫描 → QSPI 脚本 → 自主引导 ==")
    time.sleep(1.0)
    s.write(b"reset\n")
    time.sleep(2.0)
    ok, buf = passive_wait_login(s, 120)
    print("AUTO_BOOT_FROM_QSPI_" + ("PASS" if ok else "FAIL"))
    if not ok:
        print(buf[-400:])
        return 6
    # 登录并核对网络（此后板子已全自动，无需任何 PC 配合）
    time.sleep(1.0)
    s.write(b"\n")
    time.sleep(0.5)
    login(s)
    out = slow(s, "ip -4 addr show eth0 | grep inet", 3.0)
    print("NET:", out[-260:])
    ok100 = "192.168.1.100" in out
    print("AUTONOMOUS_BOOT_" + ("PASS" if ok100 else "PASS_NO_STATIC_IP"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
