# 板端构建与部署（Zynq-7020 V2 / 自建 Linux 5.4）

## 0. 依赖
- 交叉工具链: Vitis 2020.2 GCC 9.2（Windows 原生），armv7.toolchain.cmake（--sysroot + NEON 硬浮点，配置即文档）。
- ncnn ARM 静态库: build/ncnn-arm/src/libncnn.a（SIMPLESTL=OFF、RUNTIME_CPU=ON、OPENMP=ON，源码 third_party/ncnn-20261020，与 PC 侧 ncnn wheel/tools 同版本 20261020）。
- JPEG 解码: vendored 单头文件 stb_image.h（public domain），无 OpenCV 依赖。
- 板上运行时: libstdc++.so.6（rootfs 已有 6.0.27）+ libpthread/libm（glibc）。

## 1. PC 原生数学自测（交叉编译前必跑，验证 decode.cpp 与 Python 版同数值）

    g++ -O2 -std=c++14 -static-libgcc -static-libstdc++ deploy/zynq/test_decode_native.cpp deploy/zynq/decode.cpp -I deploy/zynq -o /tmp/tdn2 && /tmp/tdn2

    :: 期望输出 NATIVE_DECODE_PASS（合成张量: 已知框 + NMS 抑制 + letterbox 逆变换全断言）

## 2. 交叉编译（仓库根目录）

    cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=D:/Yolo-Redlight/deploy/zynq/armv7.toolchain.cmake -DIRNCNN_BUILD=D:/Yolo-Redlight/build/ncnn-arm -DIRNCNN_SRC=D:/Yolo-Redlight/third_party/ncnn-20261020 -B build/ir-infer -S deploy/zynq
    cmake --build build/ir-infer
    :: 产物: build/ir-infer/ir_infer (ARM 32bit ELF)

## 3. 引导（串口 COM31；板子停在 U-Boot 或刚复位）

    python deploy/reset_boot.py
    :: 等 Zynq> → 只读取证 → TFTP zImage + ir-yolo-edge.dtb → bootz → 登录 → 配网 192.168.1.100

- zImage 与 dtb 由 D:\tftp_root 提供（TFTP 服务随脚本自带）；dtb 由 scripts/build_board_dtb.sh 从 deploy/zynq/ir-yolo-edge.dts 编译。
- ir-yolo-edge.dtb 只含 PS 外设 + 两个 generic-uio 节点（0x40410000 ctrl / 0x40420000 status），不含厂家 PL 设计。
- **带 PL 节点的 dtb 只能在位流加载后使用**：驱动 probe 未配置的 PL 会让 CPU 卡死在 AXI 事务上，此后 Linux reboot 与 JTAG rst -system 全部失效，只能断电。

## 4. 部署（板联网时）

    bash deploy/prepare_board_kit.sh && scp -i ~/.ssh/iryl_zynq -o StrictHostKeyChecking=accept-new -r deploy/board_kit root@192.168.1.100:/root/
    ssh -i ~/.ssh/iryl_zynq root@192.168.1.100 'cd /root/board_kit && bash board_smoke.sh'
    # 出框 JSON = A4 go。主探针是 fp32-320；ncnn-int8 在 ARM 上输出退化（QEMU 预验证 0 框），板上实跑一次留作 no-go 证据

- 板端 rootfs 自带 dropbear（开机自启）与 scp。部署密钥 `~/.ssh/iryl_zynq`：`ssh-keygen -t ed25519 -N "" -f ~/.ssh/iryl_zynq` 生成，reset_boot.py 引导末尾把公钥装到板上 authorized_keys；没有密钥则 scp 时手输密码（root/root）。

## 5. 服务模式（Task 7 联动）
    ./ir_infer --port 5000 --model ir-yolov8n-fp32-320.param --bins ir-yolov8n-fp32-320.bin --imgsz 320 [--devmem|--uio]

- `--devmem`：直接 mmap /dev/mem 的 0x40410000/0x40420000（本次实测可用，不依赖 /dev/uio*）。**前置：先经 JTAG 使能 PS↔PL 桥并烧位流**（见 deploy/pl/）。
- `--uio`：/dev/uio0=ctrl /dev/uio1=status（需要 bootargs 带 `uio_pdrv_genirq.of_id=generic-uio`——reset_boot.py 已内置；5.4 的 uio_pdrv_genirq 匹配表默认为空，generic-uio 节点不会自动绑定）。

### PL 演示启动序列（每次上电后执行；位流与桥使能均为易失）

    xsct deploy/pl/pspl_bridge.tcl                                  # FCLK 门控 + 电平移位器双向使能（顺序不可颠倒、缺一即挂死）
    xsct deploy/pl/load_handshake.tcl <hs_wrapper.bit>              # JTAG 烧录回环位流
    sh /root/handshake_test.sh                                      # 回环验证 → UIO_LOOPBACK_PASS
    # 构建: vivado -mode batch -source deploy/pl/build_handshake.tcl  → hs_wrapper.bit（约10分钟）

## 6. 已知约束
- 预处理为自实现 bilinear + pad114（与 PC 端 cv2.INTER_LINEAR 数值差在 1/255 量化噪声内，A3 门与端到端目检覆盖）。
- 性能以板端实测为准（A4 回填）；演示卖点是链路而非速度（任务书口径）。
