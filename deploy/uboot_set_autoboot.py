#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""U-Boot 环境持久化：bootcmd 从 eMMC(mmc1) FAT p1 引导 zImage + ir-yolo-edge-pl.dtb，
bootargs 与 reset_boot --pl 完全同口径。saveenv 落 QSPI env。完成后立即用新 bootcmd 启动。
先打印并留存原 env（build/uboot_env_backup.txt）以便回退。
用法: SERIAL_PORT=COM12 python deploy/uboot_set_autoboot.py
"""
import os
import sys
import time

sys.path.insert(0, "deploy")
from serial_cmd import open_port, drain, login
from reset_boot import cap, wait_prompt, reboot_to_uboot, wait_for

BOOTARGS = ("console=ttyPS0,115200 root=PARTUUID=6f1b1d8b-02 rootwait rw "
            "rootfstype=ext4 uio_pdrv_genirq.of_id=generic-uio")
BOOTCMD = ("mmc dev 1; fatload mmc 1:1 0x10000000 zImage; "
           "fatload mmc 1:1 0x12000000 ir-yolo-edge-pl.dtb; "
           "bootz 0x10000000 - 0x12000000")


def main():
    s = open_port()
    time.sleep(0.5)

    def slow(cmd, secs=2.5):
        # 清 → 写 → 睡 → 读：echo 与响应都在写后立即到达，
        # 不能用 drain()（其开头会再清一次缓冲，把早到的响应吃掉）
        s.reset_input_buffer()
        s.write(cmd.encode() + b"\n")
        time.sleep(secs)
        return s.read(65536).decode("utf-8", "replace")

    print("== 1/5 到 U-Boot（如在 Linux 直接发 reboot；U-Boot 下是 harmless unknown command）==")
    s.write(b"reboot\n")
    ok, buf = wait_prompt(s, 120)
    print("PROMPT_OK" if ok else "PROMPT_TIMEOUT")
    if not ok:
        print(buf[-300:])
        return 2

    print("== 2/5 备份原 env ==")
    out = slow("printenv", 3.5)
    with open("build/uboot_env_backup.txt", "w") as fh:
        fh.write(out)
    print("env 已存 build/uboot_env_backup.txt（%d 行）" % out.count("\n"))

    print("== 3/5 设置 bootargs/bootcmd/bootdelay + saveenv ==")
    print(slow("setenv bootargs %s" % BOOTARGS)[-80:])
    print(slow("setenv bootcmd '%s'" % BOOTCMD)[-80:])
    print(slow("setenv bootdelay 3")[-80:])
    out = slow("printenv bootcmd bootargs bootdelay", 3.5)
    print(out[-700:])
    if "mmc dev 1" not in out:
        out = slow("printenv bootcmd", 3.5)
        print("RETRY:", out[-400:])
        if "mmc dev 1" not in out:
            print("SETENV_FAIL")
            return 3
    out = slow("saveenv", 3.0)
    print("SAVEENV:", out[-200:])
    if "not supported" in out or "Error" in out:
        print("SAVEENV_FAIL（env 落盘不可用；本次仅内存生效，保持 TFTP 流程）")
        return 4

    print("== 4/5 立即用新 bootcmd 启动验证 ==")
    s.reset_input_buffer()
    s.write(b"run bootcmd\n")
    t0 = time.time()
    buf = ""
    state = ""
    while time.time() - t0 < 120:
        time.sleep(0.5)
        buf += cap(s)
        if "login:" in buf or "root@" in buf[-200:]:
            state = "LOGIN"
            break
        if "Kernel panic" in buf:
            state = "PANIC"
            break
    print("BOOT_STATE", state or "TIMEOUT")
    if state != "LOGIN":
        for l in buf.splitlines()[-30:]:
            print("BOOT|", l[:180])
        return 1

    print("== 5/5 登录 + 验证 eth0 自动获得 .100 ==")
    time.sleep(1.0)
    login(s)
    time.sleep(1.0)
    out = slow("ip -4 addr show eth0 | grep inet", 3.0)
    print("NET:", out[-300:])
    ok100 = "192.168.1.100" in out
    print("AUTOBOOT_" + ("PASS" if ok100 else "PASS_NO_STATIC_IP"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
