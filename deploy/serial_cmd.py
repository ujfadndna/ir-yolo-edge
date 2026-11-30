#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""板端串口命令执行器（USB-UART CH340, 115200 8N1, root/root）。
用法:
  python deploy/serial_cmd.py read                 # 读当前控制台输出 2s
  python deploy/serial_cmd.py login                # 登录（回车→root→回车）
  python deploy/serial_cmd.py exec "命令"          # 登录后执行命令并回显
"""
import os
import sys
import time

import serial

PORT = os.environ.get("SERIAL_PORT", "COM31")
BAUD = 115200
USER = "root"
PASS = "root"


def open_port():
    s = serial.Serial(PORT, BAUD, timeout=0.2)
    s.dtr = True
    s.rts = True
    time.sleep(0.3)
    return s


def drain(s, secs=1.5):
    s.reset_input_buffer()
    time.sleep(secs)
    return s.read(65536).decode("utf-8", "replace")


def send(s, line, wait=0.6):
    s.write((line + "\n").encode())
    time.sleep(wait)
    return drain(s, 1.2)


def login(s):
    send(s, "\n", 0.8)
    joined = drain(s, 1.0)
    if "login:" in joined:
        s.write((USER + "\n").encode())
        time.sleep(0.8)
        drain(s, 0.8)
        s.write((PASS + "\n").encode())
        time.sleep(1.0)
        out2 = drain(s, 1.5)
        if "#" in out2 or "$" in out2:
            print("[LOGIN_OK]")
            return True
        print("[LOGIN_FAIL]", out2[-200:])
        return False
    print("[ALREADY_SHELL?]", joined[-200:])
    return True


def exec_cmd(s, cmd, settle=0.8):
    s.reset_input_buffer()
    s.write(b"\n")
    time.sleep(0.3)
    drain(s, 0.3)
    for ch in cmd:
        s.write(ch.encode())
        time.sleep(0.02)
    s.write(b"\n")
    time.sleep(settle)
    buf = b""
    t0 = time.time()
    while time.time() - t0 < 25:
        time.sleep(0.5)
        buf += s.read(65536)
        text = buf.decode("utf-8", "replace")
        tail = text.rstrip().splitlines()
        if tail and (tail[-1].endswith("#") or tail[-1].endswith("Zynq>")):
            break
    return buf.decode("utf-8", "replace")


def main():
    s = open_port()
    mode = sys.argv[1] if len(sys.argv) > 1 else "read"
    if mode == "read":
        print(drain(s, 2.0))
    elif mode == "login":
        login(s)
    elif mode == "exec":
        if not login(s):
            return 1
        print(exec_cmd(s, sys.argv[2]))
    s.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
