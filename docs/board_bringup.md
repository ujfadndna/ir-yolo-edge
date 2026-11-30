# 真板相机直连引导 runbook（Zynq-7020 V2 · Gate C）

> 探针优先：每步先抓证据（串口/寄存器/帧统计/对拍 txt），Agent 自审，用户眼睛只做最终验收。
> 物理操作前讲清目的因果链。板端 fp32 ~0.66 FPS 功能可用即可，不追帧率。
> 部署候选 = P1（`deploy/models/ir-perimeter-yolov8n320-fp32-320-p1.param/.bin`，同子集 0.4928，探针全绿）。

## Step 0 · 前提探针（任一不满足先解决，否则降级 QEMU 口径并如实记录）
- [ ] 板子在位：拨码 **1ON 2OFF = QSPI 正常启动**（1ON 2ON = JTAG 静默，串口/网络全静默）。
- [ ] 串口控制台 COM31 @115200 可见（`deploy/serial_cmd.py`）。
- [ ] 网线入 PC 局域网，能找到板 IP（`scripts/board_arrive.sh` / `deploy/find_board.py`）。
- [ ] **板上空闲 USB-A 口**插 Tiny1-B（参考 §6.1 待现场确认；无空闲口则相机直连不可行）。
- [ ] TFTP 根 `D:\tftp_root` 有 zImage + dtb。
- 板子与参考同为 Zynq-7020 V2（BUILD.md 已确认），dtb/位流/工具链直接适用。

## Step 1 · 引导 Linux（带 DMA 设备树）
    python deploy/reset_boot.py --pl
- 目的：用 `ir-yolo-edge-pl.dtb`（含 DMA + 保留内存）+ `mem=1008M` 引导，预留 DDR 顶部 16 MiB 给 DMA。
- 因果：厂家 dtb 的 amba_pl 在无位流时 AXI 挂死 → 必须用本项目 dtb；带 PL 节点的 dtb 只能在位流加载后使用。

## Step 2 · FCLK0 实测 100 MHz + PS↔PL 桥使能
    echo 100000000 > /sys/devices/soc0/amba/f8007000.devcfg/fclk/fclk0/set_rate   # 不通则 xsct 写 0xF8000170=0x00100A00
    xsct deploy/pl/pspl_bridge.tcl
- 因果：预处理位流在 100 MHz 下时序裕量仅 +0.4 ns，跑 200 MHz 不满足；桥使能顺序 = FCLK 门控 0xF8000178 bit0=0 → LVL_SHFTR_EN 0xF8000900=0xF → 再触 PL，缺一即挂死。

## Step 3 · 载预处理位流 + 核对
    xsct deploy/pl/load_handshake.tcl build/preproc_wrapper.bit   # 或对应 preproc 加载 tcl
- 核对 DevCfg 0xF8007014 bit13（位流已载入）+ LVL_SHFTR_EN。`ir_infer --pl` 启动会先核对，不满足即退出不挂总线。

## Gate P2 · 真板 PL 预处理逐字节对拍
    ./ir_infer --image deploy/pl/ref/test_vectors/real.yuy2 --pl --dump out.rgb --model P1.param --bins P1.bin
- 判据：out.rgb vs `deploy/pl/ref/test_vectors/real.rgb` 逐字节一致（契约 `docs/preproc-contract.md`）。
- 注意：预处理位流 status = {max14,min14}（与回环位流含义不同）。

## Gate P3 · 相机直连实时出框
    ./ir_infer --port 5000 --model ir-perimeter-yolov8n320-fp32-320-p1.param --bins ir-perimeter-yolov8n320-fp32-320-p1.bin --pl --uvc --live
    # PC: python host/live_view.py --host <板IP>
- 判据：Tiny1-B 直连 → PL 预处理 → DMA → ARM ncnn 推理 → 人框（cls=0）叠加显示；与 PC 参考同序同类。
- 告警类别默认 [0]（person）。

## 回退链（不通时如实降级，不冒充完成）
1. 相机直连不通 → 相机接 PC、板子存图推理（参考已验 A4 口径，fp32-320 出框）。
2. 真板 PL 不通 → QEMU 预验证口径（已本地通过：sim 逐字节 + 原生数学 + QEMU 出框对拍）。
3. 挂死后只允许 BSCAN 重烧，彻底恢复需断电。

## 板上注意（沿用参考裁定）
- dropbear 仅密码认证（root/root），PATH 无 /sbin（用 ifconfig），无 sftp-server（tar-over-ssh）。
- QEMU 服务运行期间不要重编同一二进制（新进程段错误）；重编后先 `pkill -x qemu-arm-static`。
- Git Bash 调 wsl：路径参数前加 `MSYS_NO_PATHCONV=1`。