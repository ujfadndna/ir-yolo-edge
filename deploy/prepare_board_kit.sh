#!/bin/bash
# 板端部署包打包（板子联网后一条命令打包）
# 用法: bash deploy/prepare_board_kit.sh   → 产出 deploy/board_kit/
# 模型两套：旧 6 类 fp32-320（A4 主探针，同图 12 框的回归基准）；新 3 类 320 原生（人 / 车 / 灯，周界报警用）。
set -e
cd "$(dirname "$0")/.."
mkdir -p deploy/board_kit/test_vectors
cp build/ir-infer/ir_infer deploy/board_kit/
cp deploy/models/ir-yolov8n-fp32-320.param deploy/models/ir-yolov8n-fp32-320.bin deploy/board_kit/
cp deploy/models/ir-yolov8n-int8-320.param deploy/models/ir-yolov8n-int8-320.bin deploy/board_kit/
cp deploy/models/ir-perimeter-yolov8n320-fp32-320.param deploy/models/ir-perimeter-yolov8n320-fp32-320.bin deploy/board_kit/
cp deploy/test_image.jpg deploy/board_kit/
cp deploy/zynq/ir-yolo-edge.dtb deploy/zynq/ir-yolo-edge-pl.dtb deploy/board_kit/
cp deploy/zynq/board_smoke.sh deploy/pl/pl_path_test.sh deploy/board_kit/
cp deploy/pl/ref/test_vectors/real.yuy2 deploy/pl/ref/test_vectors/grad.yuy2 deploy/board_kit/test_vectors/
cat > deploy/board_kit/RUN_ON_BOARD.txt <<'EOF'
# 板上（自建 Linux 5.4, root/root）:
chmod +x ir_infer
bash board_smoke.sh            # 一次跑完：系统信息 / 网口 / UIO / 旧模型 fp32-320 / int8-320 / 新 3 类模型 / 原始帧 ARM 回退
# A4 go/no-go 主探针（旧 6 类 fp32-320；PC/QEMU 参考同一张图 12 框）:
./ir_infer --model ir-yolov8n-fp32-320.param --bins ir-yolov8n-fp32-320.bin --image test_image.jpg --imgsz 320
# 新 3 类模型（人=0 / 车=1 / 灯=2），JPEG 与原始帧（ARM 侧预处理）:
./ir_infer --model ir-perimeter-yolov8n320-fp32-320.param --bins ir-perimeter-yolov8n320-fp32-320.bin --image test_image.jpg --imgsz 320
./ir_infer --model ir-perimeter-yolov8n320-fp32-320.param --bins ir-perimeter-yolov8n320-fp32-320.bin --image test_vectors/real.yuy2 --imgsz 320
# TCP 服务（上位机联动）:
./ir_infer --port 5000 --model ir-yolov8n-fp32-320.param --bins ir-yolov8n-fp32-320.bin --imgsz 320
# PL 通路（需先引导 --pl 变体、使能桥、载入位流；见 pl_path_test.sh 头部）:
sh pl_path_test.sh loopback            # 回环位流：DMA_LOOPBACK_PASS
sh pl_path_test.sh preproc real        # 预处理位流：输出写 /tmp/real_pl.rgb，PC 用 compare_board.py 对拍
# 相机实时模式（相机插板子 USB 口）:
./ir_infer --port 5000 --model ir-perimeter-yolov8n320-fp32-320.param --bins ir-perimeter-yolov8n320-fp32-320.bin --pl --uvc --live
# PC 侧: python host/live_view.py --host <板IP>
EOF
ls -la deploy/board_kit/ deploy/board_kit/test_vectors
echo "KIT_READY: tar-over-ssh 部署见 scripts/board_arrive.sh（板端无 sftp-server）"
