#!/usr/bin/env python3
"""把 Vivado .bit 转成 Zynq PCAP 能载入的字节交换 .bin。

内核 fpga_manager 明示 "must be a byte swapped .bin"：剥掉 ASCII 头到同步字
0xAA995566，再把每个 32 位字内的字节反转。JTAG 在本板 0 targets，PCAP 是唯一载位流路径。

用法: python scripts/bit_byteswap.py <in.bit> <out.bin>
"""
import sys

SYNC = bytes.fromhex("aa995566")


def byteswap(bit: bytes) -> bytes:
    off = bit.find(SYNC)
    if off < 0:
        raise SystemExit("SYNC_NOT_FOUND: 不是 Vivado .bit（找不到 aa995566）")
    pay = bit[off:]
    if len(pay) % 4:
        raise SystemExit("UNALIGNED_PAYLOAD: %d 字节不是 4 的倍数" % len(pay))
    return b"".join(pay[i:i + 4][::-1] for i in range(0, len(pay), 4))


def main() -> None:
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    with open(sys.argv[1], "rb") as f:
        bit = f.read()
    out = byteswap(bit)
    with open(sys.argv[2], "wb") as f:
        f.write(out)
    print("BIT_BYTESWAP_OK %s -> %s  header=%d  payload=%d  first_word=%s"
          % (sys.argv[1], sys.argv[2], len(bit) - len(out), len(out), out[:4].hex()))


if __name__ == "__main__":
    main()