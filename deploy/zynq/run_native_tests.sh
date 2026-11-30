#!/bin/bash
# 板端 C++ 纯逻辑的 PC 原生单测（不依赖板子）：decode 解码、pl_dma 寄存器时序、preproc_stats 窗口计算。
# 末行 NATIVE_ALL_PASS；任一编译或运行失败则 exit 1。静态链接 libstdc++，规避 MSYS DLL 0xC0000139。
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd -P)
OUT=$ROOT/build/native-tests
mkdir -p "$OUT"
cd "$ROOT"
for t in decode pl_dma preproc_stats; do
    case $t in
        decode) srcs="deploy/zynq/test_decode_native.cpp deploy/zynq/decode.cpp" ;;
        pl_dma) srcs="deploy/zynq/test_pl_dma_native.cpp deploy/zynq/pl_dma.cpp" ;;
        preproc_stats) srcs="deploy/zynq/test_preproc_stats_native.cpp" ;;
    esac
    g++ -O2 -std=c++14 -static-libgcc -static-libstdc++ -I deploy/zynq $srcs -o "$OUT/test_$t.exe"
    # 测试程序的退出码才是判据，不能让管道末尾的 tail 把它盖掉
    if ! out=$("$OUT/test_$t.exe" 2>&1); then
        echo "$out" | tail -3
        exit 1
    fi
    echo "$out" | tail -1
done
echo "NATIVE_ALL_PASS"
