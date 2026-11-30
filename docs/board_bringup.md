# 真板相机直连引导 runbook（Zynq-7020 V2 · Gate C）

> 探针优先：每步先抓证据（串口/寄存器/帧统计/对拍 txt），Agent 自审，用户眼睛只做最终验收。
> 物理操作前讲清目的因果链。板端 fp32 ~0.66 FPS 功能可用即可，不追帧率。
> 部署候选 = P1（`deploy/models/ir-perimeter-yolov8n320-fp32-320-p1.param/.bin`，同子集 0.4928，探针全绿）。

## Step 0 · 前提探针（任一不满足先解决，否则降级 QEMU 口径并如实记录）
- [ ] 板子在位：拨码 **1ON 2OFF = QSPI 正常启动**（1ON 2ON = JTAG 静默，串口/网络全静默）。
- [ ] 串口控制台 **COM12** @115200 可见（`deploy/serial_cmd.py`，`SERIAL_PORT=COM12`）。COM31 是参考板的旧值，本板不适用。
- [ ] 网线入 PC 局域网，能找到板 IP（`scripts/board_arrive.sh` / `deploy/find_board.py`）。
- [ ] **板上空闲 USB-A 口**插 Tiny1-B（参考 §6.1 待现场确认；无空闲口则相机直连不可行）。
- [ ] TFTP 根 `D:\tftp_root` 有 zImage + dtb。
- 板子与参考同为 Zynq-7020 V2（BUILD.md 已确认），dtb/位流/工具链直接适用。

## Step 1 · 引导 Linux（带 DMA 设备树）
    python deploy/reset_boot.py --pl
- 目的：用 `ir-yolo-edge-pl.dtb`（含 DMA + 保留内存节点）引导。**bootargs 完全不变**。
- 保留内存由设备树 `reserved-memory/dma-buf@3f000000`（`no-map`）划出，大小见该节点 `reg`；
  同一段物理地址再挂一个 `generic-uio` 节点 → `/dev/uio4`，用户态拿到**非缓存**映射（HP 口非一致，必须走它）。
- **不要用 bootargs `mem=1008M`**：本板实测它会让内核在打印第一行日志前无声卡死
  （内核窗口是 `10000000-3fffffff` 共 768 MB，`mem=` 会整段删掉重建）。见 `deploy/boot_args.py:8`。
- 因果：厂家 dtb 的 amba_pl 在无位流时 AXI 挂死 → 必须用本项目 dtb；带 PL 节点的 dtb 只能在位流加载后使用。

## Step 2+3 · 桥使能 + PCAP 载位流（JTAG 已死，这是唯一路径）
    bash deploy/pl/conv_deploy.sh          # 卷积加速器：编译驱动→字节交换→部署→载位流→板测，一条命令
    # 或分步：
    bash deploy/bssh.sh "sh /root/conv/conv_bringup.sh"
- **JTAG 放弃**：Digilent FT232H 补完 Adept + ftd2xx64.dll 后仍 0 targets。`xsct pspl_bridge.tcl` /
  `load_handshake.tcl` 等 TCL 全部失效，只留作寄存器序列的文档参考。
- 桥使能改走板端 `/sbin/devmem`（PATH 不含 /sbin，必须全路径），顺序不可颠倒：
  SLCR 解锁 `0xF8000008=0xDF0D` → FCLK0 门控关 + `0xF8000170` divisor=10（100 MHz）+ 门控开 →
  电平移位 `0xF8000900=0xF`（**严禁 0xFA，会挂死**）→ PL 复位清 0 `0xF8000240=0`。
- 位流必须是**字节交换 .bin**（内核明示 "must be a byte swapped .bin"）：
  `python scripts/bit_byteswap.py <in.bit> <out.bin>` 剥头到同步字 `AA995566` 再每 32 位字内字节反转，
  放进 `/lib/firmware`，`echo conv.bin > /sys/class/fpga_manager/fpga0/firmware`。
- 核对：DevCfg `0xF8007014` **bit10=1**（PCAP 完成）、`0xF8000900` 读回 `0xF`、`0xF8000170` 读回 `0x00200A00`。
- `ir_infer --pl` 启动会先核对这些位，不满足即退出不挂总线。

## Gate P2 · 真板 PL 预处理逐字节对拍
    ./ir_infer --image deploy/pl/ref/test_vectors/real.yuy2 --pl --dump out.rgb --model P1.param --bins P1.bin
- 判据：out.rgb vs `deploy/pl/ref/test_vectors/real.rgb` 逐字节一致（契约 `docs/preproc-contract.md`）。
- 注意：预处理位流 status = {max14,min14}（与回环位流含义不同）。

## Gate P3 · 相机直连实时出框
    ./ir_infer --port 5000 --model ir-perimeter-yolov8n320-fp32-320-p1.param --bins ir-perimeter-yolov8n320-fp32-320-p1.bin --pl --uvc --live
    # PC: python host/live_view.py --host <板IP>
- 判据：Tiny1-B 直连 → PL 预处理 → DMA → ARM ncnn 推理 → 人框（cls=0）叠加显示；与 PC 参考同序同类。
- 告警类别默认 [0]（person）。

## Gate C2 · 卷积加速器单层基线（conv1x1 PoC，32→32 @80×80）
    bash deploy/pl/conv_deploy.sh
- 判据：`VERIFY_ERR=0 / 204800` 且 `PL_CONV_MS` 在 8.25±0.5。
- 2026-11-30 实测（重建 v8 位流后）：PL **8.251 / 8.253 / 8.255 ms**（三次，极稳），cosim 3.083 ms，
  VERIFY_ERR=0，DSP 32，WNS +0.646 ns @100 MHz。
- **诚实基线注意**：同板 ARM NEON int8 同形状实测 **23.6–30.2 ms**（抖动来自板上并发的
  `ir_infer --live` 服务，loadavg≈1.6），不是源码注释里记的 17.1 ms。加速比按当次同环境实测值算，
  且整网 headline 应对照 **ARM ncnn fp32 整帧 1.34 s**，不是这个单层微基准，更不是朴素 C 循环（1813 ms）。

## 回退链（不通时如实降级，不冒充完成）
1. 相机直连不通 → 相机接 PC、板子存图推理（参考已验 A4 口径，fp32-320 出框）。
2. 真板 PL 不通 → QEMU 预验证口径（已本地通过：sim 逐字节 + 原生数学 + QEMU 出框对拍）。
3. 挂死后只能断电恢复（JTAG 已死，BSCAN 重烧这条路不通）。

## 板上注意（沿用参考裁定）
- dropbear 仅密码认证（root/root），PATH 无 /sbin（用 ifconfig），无 sftp-server（tar-over-ssh）。
- QEMU 服务运行期间不要重编同一二进制（新进程段错误）；重编后先 `pkill -x qemu-arm-static`。
- Git Bash 调 wsl：路径参数前加 `MSYS_NO_PATHCONV=1`。