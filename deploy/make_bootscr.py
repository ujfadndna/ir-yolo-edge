#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成 U-Boot legacy script uImage（boot.scr）。无 mkimage 环境（Vitis 2020.2 未带），
按 legacy uImage 64 字节头规范直接生成；正确性由板端 source 命令 CRC 校验兜底。
格式：big-endian：magic(0x27051956) hcrc time size load entry dcrc os arch type comp name[32]。
"""
import struct
import sys
import time
import zlib

IH_OS_LINUX = 5
IH_ARCH_ARM = 2
IH_TYPE_SCRIPT = 6  # IH_TYPE 枚举：0=invalid 1=standalone 2=kernel 3=ramdisk 4=multi 5=firmware 6=script
MAGIC = 0x27051956


def make_bootscr(text_path, out_path, name=b"autoboot"):
    data = open(text_path, "rb").read()
    dcrc = zlib.crc32(data) & 0xFFFFFFFF
    t = int(time.time())
    hdr = struct.pack(">IIIIIIIBBBB32s",
                      MAGIC, 0, t, len(data),
                      0, 0, dcrc,
                      IH_OS_LINUX, IH_ARCH_ARM, IH_TYPE_SCRIPT, 0,
                      name[:32])
    hcrc = zlib.crc32(hdr) & 0xFFFFFFFF
    hdr = hdr[:4] + struct.pack(">I", hcrc) + hdr[8:]
    open(out_path, "wb").write(hdr + data)
    print("BOOTSCR_OK %s data=%dB dcrc=0x%08x hcrc=0x%08x" % (out_path, len(data), dcrc, hcrc))


if __name__ == "__main__":
    text, out = sys.argv[1], sys.argv[2]
    make_bootscr(text, out)
