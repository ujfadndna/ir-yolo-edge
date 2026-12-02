#!/bin/bash
# 全量引擎一键板测：编译驱动 → 字节交换位流 → 部署 blob/向量/用例 → PCAP 载入 → 逐层对拍 + 整网对拍。
# 用法: bash deploy/pl/engine_deploy.sh [--no-load] [--skip-full]
#   --no-load    板上已是同一位流时只重跑
#   --skip-full  只跑逐层对拍（S4），不跑整网（S5）
set -e
cd "$(dirname "$0")/../.."
CC_DOS=D:/Xilinx/Vitis/2020.2/gnu/aarch32/nt/gcc-arm-linux-gnueabi/bin/arm-linux-gnueabihf-gcc.exe
CXX_DOS=D:/Xilinx/Vitis/2020.2/gnu/aarch32/nt/gcc-arm-linux-gnueabi/bin/arm-linux-gnueabihf-g++.exe
CC_NIX=/mnt/d/Xilinx/Vitis/2020.2/gnu/aarch32/nt/gcc-arm-linux-gnueabi/bin/arm-linux-gnueabihf-gcc.exe
CXX_NIX=/mnt/d/Xilinx/Vitis/2020.2/gnu/aarch32/nt/gcc-arm-linux-gnueabi/bin/arm-linux-gnueabihf-g++.exe
# 双模式（2026-12-01 实测）：Msys(Git Bash) 的 Windows ssh/工具用 D:/ 路径；
# WSL bash 解析不了 C:/、D:/ 盘符路径，必须 /mnt/d/...（同 bssh.sh 的 askpass 修复）
if [ "$(uname -o)" = "Msys" ]; then
    CC="$CC_DOS"; CXX="$CXX_DOS"; PYBIN=python
else
    CC="$CC_NIX"; CXX="$CXX_NIX"; PYBIN=$(command -v python3 || command -v python)
fi
BIT=build/engine-vivado/engine_accel.runs/impl_1/engine_top_wrapper.bit
LOAD=1; FULL=1; FCLK_DIV=${FCLK_DIV:-10}   # M2b：FCLK0 = IO_PLL 1000MHz / DIVISOR0（10=100MHz, 9=111MHz, 7=143MHz）
for a in "$@"; do case "$a" in --no-load) LOAD=0 ;; --skip-full) FULL=0 ;; esac; done
B="bash $PWD/deploy/bssh.sh"
F="-O2 -march=armv7-a -mfpu=neon -mfloat-abi=hard"

echo "== 1/5 交叉编译 =="
"$CC" $F accel/engine_driver.c -o build/engine_driver
"$CXX" $F -std=c++14 -Ideploy/zynq deploy/zynq/test_pl_full.cpp deploy/zynq/pl_full.cpp -o build/test_pl_full

echo "== 2/5 字节交换 =="
[ "$LOAD" = 1 ] && "$PYBIN" scripts/bit_byteswap.py "$BIT" build/engine.bin

echo "== 3/5 部署 =="
ST=build/engine_deploy
rm -rf "$ST"; mkdir -p "$ST/root/conv" "$ST/lib/firmware"
cp build/engine_driver build/test_pl_full build/pl_blob.bin build/pl_ops.bin "$ST/root/conv/"
cp build/engine_vectors.bin "$ST/root/conv/"
[ "$FULL" = 1 ] && cp -r build/plfull_case "$ST/root/conv/"
sed "s/conv\.bin/engine.bin/g; s/\${FCLK_DIV:-10}/\${FCLK_DIV:-$FCLK_DIV}/" deploy/pl/conv_bringup.sh > "$ST/root/conv/engine_bringup.sh"
[ "$LOAD" = 1 ] && cp build/engine.bin "$ST/lib/firmware/"
tar -C "$ST" -cf - root lib | $B "cd / && tar -xf - && chmod +x /root/conv/engine_driver /root/conv/test_pl_full"

echo "== 4/5 桥使能 + PCAP 载入 =="
[ "$LOAD" = 1 ] && $B "sh /root/conv/engine_bringup.sh"

echo "== 5/5 板测 =="
$B "/root/conv/engine_driver /root/conv/engine_vectors.bin" 2>&1 | tee build/engine_board_result.log
if [ "$FULL" = 1 ]; then
    $B "mkdir -p /root/conv/out && /root/conv/test_pl_full /root/conv/pl_blob.bin /root/conv/pl_ops.bin /root/conv/plfull_case /root/conv/out" 2>&1 | tee build/plfull_board_result.log
    mkdir -p build/plfull_board
    $B "cd /root/conv && tar -cf - out" | tar -C build/plfull_board -xf - --strip-components=1
    "$PYBIN" scripts/check_pl_full.py --out docs/metrics/metrics_pl_full_board.json
fi
grep -q "ENGINE_BOARD_ERR=0 " build/engine_board_result.log && echo "ENGINE_DEPLOY_PASS" || { echo "ENGINE_DEPLOY_FAIL"; exit 1; }