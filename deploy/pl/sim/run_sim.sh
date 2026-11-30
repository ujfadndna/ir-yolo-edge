#!/bin/bash
# y14_preproc 仿真对拍（S1 / 门 P1）：xvlog → xelab 一次，逐组测试向量跑 xsim。
# 末行 PREPROC_SIM_PARITY_MAXDIFF=<n> BAD=<0|1>；任一组字节差非 0 或 STATUS/TLAST 不符则 exit 1。
# 用法: bash deploy/pl/sim/run_sim.sh
set -e
ROOT=$(cd "$(dirname "$0")/../../.." && pwd -P)
VEC=$ROOT/deploy/pl/ref/test_vectors
SIM=$ROOT/build/preproc-sim
if ! command -v xvlog >/dev/null 2>&1; then
    source "${XILINX_VIVADO:-/d/Xilinx/Vivado/2020.2}/settings64.sh"
fi
ROOTW=$(cygpath -m "$ROOT" 2>/dev/null || echo "$ROOT")

mkdir -p "$SIM"
cd "$SIM"
# 被测模块按纯 Verilog-2001 编译（与综合一致）；测试台用 -sv，允许 $sformatf 等系统函数
xvlog -log xvlog.log "$ROOT/deploy/pl/rtl/y14_preproc.v" > xvlog.out 2>&1 || { cat xvlog.out; exit 1; }
xvlog -sv -log xvlog_tb.log "$ROOT/deploy/pl/rtl/tb_y14_preproc.v" > xvlog_tb.out 2>&1 || { cat xvlog_tb.out; exit 1; }
xelab --debug off tb_y14_preproc -s tb_snap -log xelab.log > xelab.out 2>&1 || { cat xelab.out; exit 1; }

MAX=0
BAD=0
for j in "$VEC"/*.json; do
    name=$(basename "$j" .json)
    read -r lo gain mn mx < <(python -c "import json,sys;d=json.load(open(sys.argv[1]));print(d['lo'],d['gain'],d['min14'],d['max14'])" "$j")
    # 参数经文件传入：xsim 的 Windows 启动器会把含 "=" 的命令行参数拆开，plusarg 用不了
    printf '%s\n' "$ROOTW/deploy/pl/ref/test_vectors/ $name $lo $gain $mn $mx" > tb_params.txt
    xsim tb_snap -runall > "xs_$name.log" 2>&1 || { tail -5 "xs_$name.log"; BAD=1; continue; }
    line=$(grep TB_CASE "xs_$name.log" || true)
    echo "$line"
    d=$(printf '%s' "$line" | sed -n 's/.*MAXDIFF=\([0-9]*\).*/\1/p')
    [ -n "$d" ] || d=999
    [ "$d" -gt "$MAX" ] && MAX=$d
    printf '%s' "$line" | grep -q "STATUS_OK=1" || BAD=1
    printf '%s' "$line" | grep -q "TLAST_OK=1" || BAD=1
done
echo "PREPROC_SIM_PARITY_MAXDIFF=$MAX BAD=$BAD"
[ "$MAX" -eq 0 ] && [ "$BAD" -eq 0 ]
