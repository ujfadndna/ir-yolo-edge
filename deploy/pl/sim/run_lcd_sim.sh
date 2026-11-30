#!/bin/bash
# lcd_frame 仿真对拍（P0/P2）：真实帧 memh + 全帧逐像素比对，末行 SIM_PASS/SIM_FAIL。
# 用法: bash deploy/pl/sim/run_lcd_sim.sh [nearest|bilinear]  （默认 nearest）
set -e
ROOT=$(cd "$(dirname "$0")/../../.." && pwd -P)
MODE=${1:-nearest}
SIM=$ROOT/build/lcdsim
SRC=$ROOT/build/lcd_words.bin          # 真实帧存 dump（--dump-lcd 产物，可换）
if ! command -v xvlog >/dev/null 2>&1; then
    source "${XILINX_VIVADO:-/d/Xilinx/Vivado/2020.2}/settings64.sh"
fi

mkdir -p "$SIM"
python "$ROOT/deploy/pl/ref/lcd_ref.py" bin2memh "$SRC" "$SIM/frame.memh"
python "$ROOT/deploy/pl/ref/lcd_ref.py" expect "$SRC" "$SIM/expected.memh" --mode "$MODE"

cd "$SIM"
xvlog -log xvlog.log "$ROOT/deploy/pl/rtl/lcd_frame.v" > xvlog.out 2>&1 || { cat xvlog.out; exit 1; }
xvlog -log xvlog_tb.log "$ROOT/deploy/pl/rtl/tb_lcd_frame.v" > xvlog_tb.out 2>&1 || { cat xvlog_tb.out; exit 1; }
xelab --debug off tb_lcd_frame -s tb_snap -log xelab.log > xelab.out 2>&1 || { cat xelab.out; exit 1; }
xsim tb_snap -runall > xs_lcd.log 2>&1 || { tail -5 xs_lcd.log; exit 1; }
grep -E "FIRSTDIFF|BAD_LINE|SIM_PASS|SIM_FAIL" xs_lcd.log
grep -q "SIM_PASS" xs_lcd.log
