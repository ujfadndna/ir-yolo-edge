#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""U-Boot 提示符下发 boot（distro 扫描 → QSPI 脚本槽 → 自主引导），被动等登录并核对网络。"""
import sys
import time

sys.path.insert(0, "deploy")
from serial_cmd import open_port, login
from reset_boot import cap


def main():
    s = open_port()
    s.write(b"boot\n")
    t0 = time.time()
    buf = ""
    state = "TIMEOUT"
    while time.time() - t0 < 150:
        time.sleep(0.5)
        buf += cap(s)
        if "root@" in buf[-200:]:
            state = "LOGIN"
            break
        if "Zynq>" in buf[-60:] and time.time() - t0 > 60:
            state = "BACK_TO_PROMPT"
            break
    print("BOOT_STATE", state, "%.0fs" % (time.time() - t0))
    if state != "LOGIN":
        for l in buf.splitlines()[-15:]:
            print("|", l[:150])
        return 1
    time.sleep(1.0)
    login(s)
    s.write(b"ip -4 addr show eth0 | grep inet\n")
    time.sleep(2.0)
    print("NET:", repr(s.read(65536).decode("utf-8", "replace"))[:300])
    print("SERIAL_BOOT_OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
