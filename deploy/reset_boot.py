#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""板子停在 U-Boot（或复位后进入 U-Boot）时一条命令引导到 Linux:
等 Zynq> → 只读取证（PL 状态/分区/QSPI 工厂启动件）→ TFTP zImage + ir-yolo-edge.dtb → bootz → 登录 → 配网 → 装 ssh 公钥 → 报告。
等待期间若板子已自行启动进 Linux（错过 U-Boot 窗口），自动登录并 reboot 回 U-Boot，无需再次上电。
TFTP 服务随脚本自带（:69 已被占用则复用）。网络环境只改内存不 saveenv。全程原始串口字节落 deploy/boot_full_<时间戳>.log。
用法: python deploy/reset_boot.py [等待提示符秒=100] [debug] [引导后监控秒=0] [--dtb 文件名] [--mem 大小] [--pl]
    # debug = bootargs 追加 initcall_debug；监控秒 >0 时引导完成后继续抓串口，崩溃/重启现场落盘
    # --pl = --dtb ir-yolo-edge-pl.dtb：带 DMA 与保留内存节点的设备树，bootargs 不变
"""
import os
import re
import socket
import struct
import sys
import threading
import time

sys.path.insert(0, "deploy")
from serial_cmd import PASS, USER, open_port, exec_cmd, login, send
from boot_args import parse as parse_boot_args

LOG_PATH = "deploy/boot_full_%s.log" % time.strftime("%Y%m%d-%H%M%S")
LOG = open(LOG_PATH, "wb")

TFTP_ROOT = "D:/tftp_root"
PUBKEY_PATH = os.path.expanduser("~/.ssh/iryl_zynq.pub")
SCRATCH = 0x10000000  # 取证转储区，随后被 zImage 覆盖
ZIMAGE_ADDR = 0x10000000
DTB_ADDR = 0x12000000
DTB = "ir-yolo-edge.dtb"
ROOT = "PARTUUID=6f1b1d8b-02"


def detect_server_ip():
    """本机在 192.168.1.0/24 上的实际地址（TFTP serverip / 连通性检查）。
    历史上 PC 固定 .3，DHCP 换址后硬编码失效（2026-12-01 实测 PC=.4）。"""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("192.168.1.1", 80))
        return s.getsockname()[0]
    except OSError:
        return "192.168.1.3"
    finally:
        s.close()


SERVER_IP = detect_server_ip()


def cap(s):
    data = s.read(65536)
    LOG.write(data)
    return data.decode("utf-8", "replace")


def wait_for(s, token, timeout, paced_cmd=None):
    t0 = time.time()
    buf = ""
    if paced_cmd is not None:
        for ch in paced_cmd:
            s.write(ch.encode())
            time.sleep(0.02)
        s.write(b"\n")
    while time.time() - t0 < timeout:
        time.sleep(0.5)
        buf += cap(s)
        if token in buf:
            return True, buf
    return False, buf


def ensure_tftp():
    probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        probe.bind(("", 69))
        probe.close()
    except OSError:
        print("TFTP: :69 已有服务（复用）")
        return
    try:
        import tftpy
    except ImportError as exc:
        print("TFTP_START_FAIL:", exc, "→ pip install tftpy")
        return
    threading.Thread(target=tftpy.TftpServer(TFTP_ROOT).listen, args=("0.0.0.0", 69), daemon=True).start()
    print("TFTP_OK: 本进程内起服务 :69 root=%s" % TFTP_ROOT)


def ssh_install_cmd(pubkey):
    return ("mkdir -p /root/.ssh && chmod 700 /root/.ssh && { grep -qF '%s' /root/.ssh/authorized_keys 2>/dev/null"
            " || echo '%s' >> /root/.ssh/authorized_keys; } && chmod 600 /root/.ssh/authorized_keys && echo SSH_KEY_OK"
            % (pubkey, pubkey))


def reboot_to_uboot(s):
    for line, wait in ((USER, 1.0), (PASS, 1.5)):
        s.write((line + "\n").encode())
        time.sleep(wait)
        cap(s)
    s.write(b"reboot\n")


def wait_prompt(s, timeout, every=1.5):
    """等 U-Boot 提示符：期间定时回车，既唤醒已在提示符空闲的板子，也打断 autoboot。"""
    t0 = time.time()
    next_enter = t0
    next_reboot = t0
    buf = ""
    reboots = 0
    while time.time() - t0 < timeout:
        if "login:" in buf[-300:]:
            buf = ""
            if reboots < 3 and time.time() >= next_reboot:
                reboots += 1
                next_reboot = time.time() + 30
                print("  控制台是 Linux 登录提示（板子已自行启动进系统）→ 软件重启回 U-Boot，第 %d 次" % reboots)
                reboot_to_uboot(s)
        now = time.time()
        if now >= next_enter:
            s.write(b"\n")
            next_enter = now + every
        chunk = cap(s)
        if chunk:
            buf += chunk
            if "Zynq>" in buf[-64:]:
                return True, buf
    return False, buf


def ub_read(s, cmd, width):
    """执行 U-Boot md 回读，解析十六进制列为整数列表（width=2 字节流 / 4 大端字）。"""
    out = exec_cmd(s, cmd, 0.8)
    vals = []
    pat = re.compile(r"^\s*[0-9a-f]{8}:\s+((?:[0-9a-f]{%d}\s+)+)" % width)
    for line in out.splitlines():
        m = pat.match(line)
        if m:
            vals += [int(h, 16) for h in m.group(1).split()]
    return vals


def sf_dump(s, qspi_off, nbytes, width):
    exec_cmd(s, "sf probe", 0.8)
    exec_cmd(s, "sf read 0x%x 0x%x 0x%x" % (SCRATCH, qspi_off, nbytes), 1.0)
    count = nbytes if width == 2 else nbytes // width
    return ub_read(s, "md.%s 0x%x 0x%x" % ("b" if width == 2 else "l", SCRATCH, count), width)


def ub_evidence(s):
    print("== 1a/6 U-Boot 只读取证 ==")
    st = ub_read(s, "md.l 0xf8007014 1", 4)
    if st:
        print("DEVCFG_STATUS=0x%08x → %s" % (st[0], "PL 已配置 (PCFG_INIT_B=1)" if st[0] & (1 << 13) else "PL 未配置 (PCFG_INIT_B=0)"))
    for d in (0, 1):
        print("mmc %d:" % d)
        print(exec_cmd(s, "mmc dev %d; part list mmc %d" % (d, d), 1.2)[-900:])
    print("SD p1 (FAT):")
    print(exec_cmd(s, "fatls mmc 0:1", 1.2)[-700:])
    print("fpga cmd:")
    print(exec_cmd(s, "fpga", 0.8)[-300:])
    st2 = ub_read(s, "md.l 0xf8000218 2", 4)
    if st2:
        print("REBOOT_STATUS=0x%08x/0x%08x（FSBL 会清 sticky 位，仅供旁证）" % (st2[0], st2[1] if len(st2) > 1 else 0))
    words = sf_dump(s, 0, 0x100, 4)
    if len(words) >= 0x30:
        print("QSPI BOOT.BIN 头: magic=%r" % struct.pack(">I", words[0]).decode("latin1"))
        for i, off in enumerate((0x40, 0x60, 0x80, 0xA0, 0xC0)):
            h = words[off // 4: off // 4 + 6]
            if len(h) < 6 or h[1] == 0:
                continue
            print("  分区%d: %d KB load=0x%08x exec=0x%08x off=0x%x attr=0x%x" % (i, h[1] * 4 // 1024, h[2], h[3], h[4], h[5]))
    data = bytes(sf_dump(s, 0xD20000, 0x600, 2))
    text = "".join(chr(b) if 32 <= b < 127 or b == 10 else "." for b in data[64:])
    print("QSPI 0xD20000 (boot.scr 槽) 前 700 字符:")
    print(text[:700])
    LOG.flush()


def main():
    args = parse_boot_args(sys.argv[1:])
    wait_s, debug = args.wait_s, args.debug
    global DTB
    DTB = args.dtb
    s = open_port()
    time.sleep(0.5)
    ensure_tftp()

    print("== 1/6 等待 Zynq> 提示符 (最多 %ss, 每 1.5s 回车; 原始日志 %s) ==" % (wait_s, LOG_PATH))
    ok, buf = wait_prompt(s, wait_s)
    print("PROMPT_OK" if ok else "PROMPT_TIMEOUT (板子是否已复位?)")
    if ok:
        print(buf[-200:])
    LOG.flush()
    if not ok:
        return 2

    ub_evidence(s)

    print("== 1b/6 U-Boot 网络环境（仅本次会话有效，不 saveenv）==")
    wait_for(s, "Zynq>", 30, paced_cmd="setenv ipaddr 192.168.1.100")
    wait_for(s, "Zynq>", 30, paced_cmd="setenv netmask 255.255.255.0")
    wait_for(s, "Zynq>", 30, paced_cmd="setenv serverip %s" % SERVER_IP)

    print("== 2/6 TFTP zImage (4.83MB) ==")
    ok, buf = wait_for(s, "Bytes transferred", 90, paced_cmd="tftpboot 0x%x zImage" % ZIMAGE_ADDR)
    print("ZIMAGE_OK" if ok else "ZIMAGE_FAIL")
    print(buf[-150:])
    LOG.flush()
    if not ok:
        return 3

    print("== 3/6 TFTP %s ==" % DTB)
    ok, buf = wait_for(s, "Bytes transferred", 45, paced_cmd="tftpboot 0x%x %s" % (DTB_ADDR, DTB))
    print("DTB_OK" if ok else "DTB_FAIL")
    print(buf[-150:])
    LOG.flush()
    if not ok:
        return 3

    print("== 4/6 bootargs (PARTUUID 防编号歧义) ==")
    bootargs = "console=ttyPS0,115200 root=%s rootwait rw rootfstype=ext4 uio_pdrv_genirq.of_id=generic-uio" % ROOT
    if args.mem:
        bootargs += " mem=" + args.mem  # 显式预留内存；--pl 不用它（DMA 缓冲区由设备树 reserved-memory 预留）
    if debug:
        bootargs += " initcall_debug"
    wait_for(s, "Zynq>", 30, paced_cmd="setenv bootargs " + bootargs)
    print("BOOTARGS_SET", bootargs)

    print("== 5/6 bootz 引导 Linux ==")
    s.reset_input_buffer()
    for ch in "bootz 0x%x - 0x%x" % (ZIMAGE_ADDR, DTB_ADDR):
        s.write(ch.encode())
        time.sleep(0.02)
    s.write(b"\n")
    t0 = time.time()
    buf = ""
    state = ""
    while time.time() - t0 < 150:
        time.sleep(0.5)
        buf += cap(s)
        if "login:" in buf:
            state = "LOGIN"
            break
        lines = buf[-400:].rstrip().splitlines()
        if lines and lines[-1].rstrip().endswith("#") and "root@" in lines[-1]:
            state = "LOGIN"  # 控制台自动登录（本 rootfs 无 login: 提示）
            break
        if "Kernel panic" in buf:
            state = "PANIC"
            break
        if "U-Boot 20" in buf[-400:]:
            state = "BOARD_RESET"
            break
        if "Waiting for root device" in buf and time.time() - t0 > 40:
            state = "NO_ROOT"
            break
    print("BOOT_STATE", state or "TIMEOUT", "%.1fs" % (time.time() - t0))
    if state != "LOGIN":
        lines = [l for l in buf.splitlines() if l.strip()]
        for l in lines[-40:]:
            print("BOOT|", l[:200])
        LOG.close()
        return 1

    print("== 6/6 登录 + 网络配置 + 部署密钥 ==")
    time.sleep(1.0)
    send(s, "\n", 1.0)
    ok = login(s)
    print("LOGIN_OK", ok)
    if ok:
        out = exec_cmd(s, "uname -a", 0.8); print(out[-200:])
        out = exec_cmd(s, "ip link set eth0 up 2>/dev/null; ip addr add 192.168.1.100/24 dev eth0 2>/dev/null; ip addr show eth0", 1.2)
        print("NET:", out[-350:])
        out = exec_cmd(s, "ping -c 2 %s" % SERVER_IP, 4.0); print("PING:", out[-160:])
        out = exec_cmd(s, "ls /dev/uio* 2>/dev/null; echo UIO_CHECK_DONE", 0.8); print("UIO:", out[-120:])
        if os.path.exists(PUBKEY_PATH):
            with open(PUBKEY_PATH) as fh:
                out = exec_cmd(s, ssh_install_cmd(fh.read().strip()), 1.0)
            print("SSH:", out[-160:])
        else:
            print("SSH: 未找到 %s，跳过部署密钥（scp 需手输密码）" % PUBKEY_PATH)
    LOG.close()
    print("RESET_BOOT_DONE")
    print("下一步: scp -i ~/.ssh/iryl_zynq -r deploy/board_kit root@192.168.1.100:/root/"
          " && ssh -i ~/.ssh/iryl_zynq root@192.168.1.100 'cd /root/board_kit && bash board_smoke.sh'")
    monitor_s = args.monitor_s
    if monitor_s > 0:
        print("== 7/6 串口监控 %ds（捕获崩溃/重启现场）==" % monitor_s)
        t1 = time.time()
        mbuf = ""
        while time.time() - t1 < monitor_s:
            chunk = cap(s)
            if chunk:
                mbuf = (mbuf + chunk)[-300:]
                if "Kernel panic" in mbuf:
                    print("MONITOR_EVENT: KERNEL_PANIC")
                    mbuf = ""
                elif "U-Boot 20" in mbuf:
                    print("MONITOR_EVENT: BOARD_REBOOTED（上次崩溃后的串口内容见 %s）" % LOG_PATH)
                    mbuf = ""
        print("MONITOR_DONE")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
