#!/bin/bash
# 板端冒烟脚本（root@板上运行）：A4 go/no-go 一次跑完
# 用法: 把 deploy/board_kit/ scp 到板上后: bash board_smoke.sh
set +e
echo "== 1. 系统信息 =="
uname -a; cat /proc/cpuinfo | grep -c processor
echo "== 2. 网口 =="
ifconfig eth0 2>/dev/null | grep -E "inet |eth0" || ip addr show 2>/dev/null | grep -E "inet |eth0" || echo "ifconfig/ip 均不可用（检查 PATH）"
echo "== 3. UIO 节点（dtb = ir-yolo-edge.dtb: PS-only + 2 个 generic-uio；需 PL 位流后才有实际意义） =="
ls /dev/uio* 2>/dev/null || echo "no uio (走 README 回退链: devmem 或纯 TCP 模式)"
chmod +x ir_infer 2>/dev/null
echo "== 4. 静态图推理 fp32-320（A4 go/no-go 主探针；PC/QEMU 参考同图 12 框） =="
./ir_infer --model ir-yolov8n-fp32-320.param --bins ir-yolov8n-fp32-320.bin --image test_image.jpg --imgsz 320
RC=$?
echo "== 5. 静态图推理 int8-320（预期无框：ncnn-int8 在 ARM 上退化，留作板端实证） =="
./ir_infer --model ir-yolov8n-int8-320.param --bins ir-yolov8n-int8-320.bin --image test_image.jpg --imgsz 320
echo "== 6. 新 3 类模型（人=0 / 车=1 / 灯=2）：JPEG 与原始帧（ARM 侧预处理，QEMU 参考同图） =="
./ir_infer --model ir-perimeter-yolov8n320-fp32-320.param --bins ir-perimeter-yolov8n320-fp32-320.bin --image test_image.jpg --imgsz 320
./ir_infer --model ir-perimeter-yolov8n320-fp32-320.param --bins ir-perimeter-yolov8n320-fp32-320.bin --image test_vectors/real.yuy2 --imgsz 320
echo "== SMOKE_DONE rc=$RC =="
