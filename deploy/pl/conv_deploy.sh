#!/bin/bash
# conv1x1 PoC 一键板测：交叉编译驱动 → 字节交换位流 → tar-over-ssh 部署 → PCAP 载入 + 桥使能 → 跑对拍。
# 以前这几步是手工的（字节交换没有脚本、驱动没有部署命令），这里收成一条可复现命令。
# 用法: bash deploy/pl/conv_deploy.sh [bit路径] [--no-load]
#   默认 bit = build/conv-vivado/conv_accel.runs/impl_1/conv_top_wrapper.bit
#   --no-load  板上已是同一位流时只重跑驱动，不重载
# 板端约束：dropbear 只认密码（走 bssh.sh）、无 sftp-server（tar-over-ssh）、PATH 无 /sbin、中断不送达（驱动轮询）。
set -e
cd "$(dirname "$0")/../.."
CC=D:/Xilinx/Vitis/2020.2/gnu/aarch32/nt/gcc-arm-linux-gnueabi/bin/arm-linux-gnueabihf-gcc.exe
BIT=build/conv-vivado/conv_accel.runs/impl_1/conv_top_wrapper.bit
LOAD=1
for a in "$@"; do case "$a" in --no-load) LOAD=0 ;; *) BIT="$a" ;; esac; done
B="bash $PWD/deploy/bssh.sh"
FLAGS="-O2 -march=armv7-a -mfpu=neon -mfloat-abi=hard"

echo "== 1/5 交叉编译驱动 =="
"$CC" $FLAGS accel/conv_driver.c -o build/conv_driver
"$CC" $FLAGS accel/arm_neon_bench.c -o build/arm_neon_bench

echo "== 2/5 字节交换位流 =="
if [ "$LOAD" = 1 ]; then
    python scripts/bit_byteswap.py "$BIT" build/conv.bin
else
    echo "SKIP_BYTESWAP (--no-load)"
fi

echo "== 3/5 部署 =="
ST=build/conv_deploy
rm -rf "$ST"; mkdir -p "$ST/root/conv" "$ST/lib/firmware"
cp build/conv_driver build/arm_neon_bench deploy/pl/conv_bringup.sh "$ST/root/conv/"
[ "$LOAD" = 1 ] && cp build/conv.bin "$ST/lib/firmware/"
tar -C "$ST" -cf - root lib | $B "cd / && tar -xf - && chmod +x /root/conv/conv_driver /root/conv/arm_neon_bench"

echo "== 4/5 桥使能 + PCAP 载入 =="
if [ "$LOAD" = 1 ]; then $B "sh /root/conv/conv_bringup.sh"; else echo "SKIP_LOAD"; fi

echo "== 5/5 板测 =="
$B "/root/conv/conv_driver" 2>&1 | tee build/conv_board_result.log
$B "/root/conv/arm_neon_bench" 2>&1 | tee -a build/conv_board_result.log
if grep -q "VERIFY_ERR=0 " build/conv_board_result.log; then
    echo "CONV_DEPLOY_PASS"
else
    echo "CONV_DEPLOY_FAIL"; exit 1
fi