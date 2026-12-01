#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""经串口把 RSA 公钥补进板端 authorized_keys（dropbear 2019.78 不支持 ed25519）。
在板子已登录 root shell 的前提下运行；幂等（grep 防重）。"""
import sys

sys.path.insert(0, "deploy")
from serial_cmd import open_port, send

PUB = r"C:\Users\21181\.ssh\iryl_zynq_rsa.pub"


def main():
    pub = open(PUB).read().strip()
    s = open_port()
    # 控制台已在 root shell（reset_boot 自动登录过）；先回车唤醒提示符
    send(s, "", 0.8)
    out1 = send(s, "mkdir -p /root/.ssh && chmod 700 /root/.ssh", 1.0)
    print("STEP1:", out1[-100:])
    cmd = 'grep -qF "%s" /root/.ssh/authorized_keys 2>/dev/null || echo "%s" >> /root/.ssh/authorized_keys' % (pub, pub)
    out2 = send(s, cmd, 1.0)
    print("STEP2:", out2[-100:])
    out3 = send(s, "chmod 600 /root/.ssh/authorized_keys; wc -l /root/.ssh/authorized_keys; tail -c 120 /root/.ssh/authorized_keys; echo KEY_INSTALLED", 1.2)
    print("STEP3:", out3[-300:])
    ok = "KEY_INSTALLED" in out3
    print("RSA_KEY_INSTALL_" + ("OK" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
