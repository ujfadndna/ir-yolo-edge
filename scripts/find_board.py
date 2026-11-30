#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""协作点①自动发现：板子上电插网线后运行，自动找到板子 IP 并验证推理服务端口。
用法: python scripts/find_board.py [--net 192.168.1.0/24] [--wait 600] [--interval 10]
原理: 并发 ping 扫描 → ARP 表取 MAC 厂商前缀 → 对候选 IP 试 SSH(22)/板端口(5000)。
板子默认 root/root；找到后提示: bash deploy/prepare_board_kit.sh && scp -r deploy/board_kit root@<IP>:/root/iryl/
"""
import argparse
import concurrent.futures
import ipaddress
import re
import socket
import subprocess
import time


def ping(ip: str, timeout_ms: int = 400) -> bool:
    r = subprocess.run(["ping", "-n", "1", "-w", str(timeout_ms), str(ip)],
                       capture_output=True, timeout=timeout_ms / 1000 + 3)
    return r.returncode == 0


def sweep(net: str):
    hosts = list(ipaddress.ip_network(net).hosts())
    alive = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=64) as ex:
        for ip, ok in zip(hosts, ex.map(lambda h: ping(str(h)), hosts)):
            if ok:
                alive.append(str(ip))
    return alive


def arp_mac(ip: str) -> str:
    try:
        out = subprocess.run(["arp", "-a", str(ip)], capture_output=True, text=True, timeout=5).stdout
        m = re.search(r"([0-9a-fA-F]{2}[-:]){5}[0-9a-fA-F]{2}", out)
        return m.group(0) if m else "?"
    except Exception:
        return "?"


def port_open(ip: str, port: int, t: float = 2.0) -> bool:
    try:
        with socket.create_connection((ip, port), timeout=t):
            return True
    except OSError:
        return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--net", default="192.168.1.0/24")
    ap.add_argument("--wait", type=int, default=0, help="循环等待秒数（0=扫一次退出）")
    ap.add_argument("--interval", type=int, default=10)
    args = ap.parse_args()

    deadline = time.time() + args.wait
    while True:
        alive = sweep(args.net)
        print(f"[{time.strftime('%H:%M:%S')}] alive: {alive}", flush=True)
        hits = []
        for ip in alive:
            ssh = port_open(ip, 22)
            if ssh:
                mac = arp_mac(ip)
                hits.append((ip, mac))
                print(f"  SSH@{ip} mac={mac}")
        for ip, mac in hits:
            if port_open(ip, 5000, 1.0):
                print(f"  [!] {ip}:5000 已有推理服务在跑（可能是上次的 ir_infer）")
        if hits:
            ip = hits[0][0]
            print("BOARD_GUESS=" + ip)
            print(f"下一步: bash deploy/prepare_board_kit.sh && scp -r deploy/board_kit root@{ip}:/root/iryl/")
            print(f"板上: cd /root/iryl && ./ir_infer --model ir-yolov8n-fp32-320.param --bins ir-yolov8n-fp32-320.bin --image test_image.jpg --imgsz 320")
            return 0
        if args.wait and time.time() < deadline:
            time.sleep(args.interval)
        else:
            print("未发现 SSH 主机（板子未上电/未插网线）")
            return 1


if __name__ == "__main__":
    raise SystemExit(main())
