#!/bin/bash
# 探针一键板测：编译 probe_driver → 字节交换 → 部署 → PCAP 载入 → 跑带宽 + 64 路 MAC。
# 用法: bash deploy/pl/probe_deploy.sh [--no-load]
set -e
cd "$(dirname "$0")/../.."
CC=D:/Xilinx/Vitis/2020.2/gnu/aarch32/nt/gcc-arm-linux-gnueabi/bin/arm-linux-gnueabihf-gcc.exe
BIT=build/probe-vivado/probe_accel.runs/impl_1/probe_top_wrapper.bit
LOAD=1
[ "$1" = "--no-load" ] && LOAD=0
B="bash $PWD/deploy/bssh.sh"

echo "== 1/4 交叉编译 =="
"$CC" -O2 -march=armv7-a -mfpu=neon -mfloat-abi=hard accel/probe_driver.c -o build/probe_driver
echo "== 2/4 字节交换 =="
[ "$LOAD" = 1 ] && python scripts/bit_byteswap.py "$BIT" build/probe.bin
echo "== 3/4 部署 + 载入 =="
ST=build/probe_deploy
rm -rf "$ST"; mkdir -p "$ST/root/conv" "$ST/lib/firmware"
cp build/probe_driver "$ST/root/conv/"
sed 's/conv\.bin/probe.bin/g' deploy/pl/conv_bringup.sh > "$ST/root/conv/probe_bringup.sh"
[ "$LOAD" = 1 ] && cp build/probe.bin "$ST/lib/firmware/"
tar -C "$ST" -cf - root lib | $B "cd / && tar -xf - && chmod +x /root/conv/probe_driver"
[ "$LOAD" = 1 ] && $B "sh /root/conv/probe_bringup.sh"
echo "== 4/4 板测 =="
$B "/root/conv/probe_driver" 2>&1 | tee build/probe_board_result.log