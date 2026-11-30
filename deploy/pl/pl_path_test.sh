#!/bin/sh
# 板端 PL 通路自检（在板上的 board_kit 目录里运行）。
# 前置（缺一项都可能让总线挂死、只能断电）：
#   ① 用 ir-yolo-edge-pl.dtb 引导（PC: python deploy/reset_boot.py --pl；bootargs 不变）
#   ② 已执行 deploy/pl/pspl_bridge.tcl（FCLK 门控 + 电平移位器）
#   ③ 已用 deploy/pl/load_handshake.tcl 载入对应位流
#   ir_infer 启动时还会自己核对 DevCfg bit13 与 LVL_SHFTR_EN，不满足就退出，不碰 PL。
# 用法:
#   sh pl_path_test.sh loopback          配 dmaloop_wrapper.bit：DMA 原样搬运 → DMA_LOOPBACK_PASS
#   sh pl_path_test.sh preproc [向量名]   配 preproc_wrapper.bit：FPGA 预处理连跑两遍，第二遍输出写 /tmp/<向量>_pl.rgb
#   取回后 PC: python deploy/pl/ref/compare_board.py <向量>_pl.rgb <向量名>
set +e
cd "$(dirname "$0")" || exit 1
MODEL=ir-perimeter-yolov8n320-fp32-320
DM=$(command -v devmem || echo /sbin/devmem)   # ssh 会话的 PATH 不含 /sbin
case "$1" in
  loopback)
    ./ir_infer --pl-test
    ;;
  preproc)
    V=${2:-real}
    echo "== PL 状态：FCLK0_CTRL(0xF8000170) / LVL_SHFTR_EN(0xF8000900) / DevCfg STATUS(0xF8007014) =="
    $DM 0xF8000170; $DM 0xF8000900; $DM 0xF8007014
    echo "== FPGA 预处理 + ncnn 推理（两遍，第二遍用统计出的窗口并落盘） =="
    ./ir_infer --model $MODEL.param --bins $MODEL.bin --image test_vectors/$V.yuy2 --pl --dump /tmp/${V}_pl.rgb --imgsz 320
    ls -la /tmp/${V}_pl.rgb
    ;;
  *)
    echo "用法: sh pl_path_test.sh loopback | preproc [向量名]"
    exit 2
    ;;
esac
