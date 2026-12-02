# ir-yolo-edge：跑在 FPGA 上的红外目标检测

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)
[![Vivado / Vitis HLS 2020.2](https://img.shields.io/badge/Vivado%20%2F%20HLS-2020.2-8A2BE2)](https://www.amd.com/en/products/software/adaptive-socs-and-fpga/vivado.html)
[![Device](https://img.shields.io/badge/Device-Zynq--7020%20(xc7z020)-blue)](https://www.amd.com/en/products/adaptive-socs-and-fpga/soc/zynq-7000.html)
[![Board](https://img.shields.io/badge/Board%20measured-204.6%20ms%20%2F%204.89%20FPS-green)](docs/full_pl_report.md)
[![EN](https://img.shields.io/badge/README-English-blue)](README.en.md)

> 夜间安防场景里，可见光摄像头在黑天看不清人，红外热成像可以。
> 本项目把 YOLOv8n **整网塞进一块 Zynq-7020 FPGA 的逻辑电路里**，在红外画面上实时检测
> 行人、汽车、摩托车、卡车、公交车和灯具——全程在边缘设备上完成，不依赖云端。

![demo](docs/demo/demo_person_pl_full_cut.gif)

*实时演示：整网 65 层卷积在 PL 上跑（125 MHz），红外相机 256×192 → 320×320，行人经过全程检出（置信度 0.6–0.9）。每帧 230 ms、4.35 FPS，GIF 为真实速度（未加速），原始 200 帧全尺寸版见 `docs/results/demo_person_pl_full.gif`（本机）。*

## 这个项目解决什么问题

夜间安防有两件事很难同时满足：**看得见**（红外才行）和**跑得动**（要在摄像头旁边实时出结果）。
传统做法要么把视频传回服务器——带宽贵、延迟大、隐私敏感；要么上一块 GPU——功耗和成本对一台摄像头来说太奢侈。

我们的选择更"抠"：用一块几百块钱的 SoC FPGA（Zynq-7020），把神经网络的所有卷积做成纯硬件电路，CPU 只负责打下手。
抠出来的回报是：**比 CPU 软件方案快 6.5 倍，精度几乎无损**。

## 最终成绩单（板上实测）

| 指标 | 数字 |
|---|---|
| 整帧延迟 / 帧率 | **204.6 ms / 4.89 FPS** @ 125 MHz |
| 对比 CPU 基线 | ARM 双核 fp32 ncnn 为 1340 ms，**加速约 6.5×** |
| 检测精度（INT8） | mAP50 **0.4746**，对 fp32 基线 0.4750 **几乎无损** |
| 数值正确性 | 全部 64 个卷积层与模拟器**逐位对拍 0 误差**；板端输出对拍门 PASS |
| 资源占用 | DSP 169/220（76.8%）· BRAM 83/140（59.3%）· LUT 37.7K/53.2K（70.9%） |
| 时序 | WNS **+0.118 ns**，时序收敛，DRC 关键警告 0 |

*口径说明：mAP 在 M3FD 红外数据集 300 张评估子集上计算；帧率为 10 图整网板测均值。*

## 系统怎么分工

```
 红外图像 ──letterbox + INT8 量化(ARM NEON)──┐
                                            ▼
                            ┌──────────── Zynq-7020 ────────────┐
                            │  PL（FPGA 逻辑）                   │
                            │   65 次卷积调用，全部 INT8 硬件化：  │
                            │   64 路并行 MAC · II=1 流水线       │
                            │   3×3 行缓冲 · 逐通道 requant      │
                            │   SiLU 激活查找表                  │
                            ├───────────────────────────────────┤
                            │  PS（双核 ARM Cortex-A9）          │
                            │   add/concat/maxpool/resize 胶水   │
                            │   （NEON 手工优化）+ DFL 解码       │
                            └───────────────────────────────────┘
                                            ▼ TCP
                        上位机：叠框显示 · 延迟面板 · 结果导出
```

一句话概括：**FPGA 干重活（全部卷积），ARM 干轻活（胶水算子和解码），两者之间用 int32 部分和精确衔接。**

## 硬件与工具链

- **芯片**：Zynq-7020（xc7z020）—— 双核 ARM Cortex-A9 + FPGA 逻辑，220 个 DSP48E1，约 0.6 MB BRAM
- **工具链**：Vivado / Vitis HLS / Vitis 2020.2，加速器由 HLS C++ 生成
- **部署形态**：QSPI 启动，PS 侧跑 Linux，寄存器经 UIO 映射，权重与激活走 DDR（HP 口）流式供给

## 值得一提的几个技术细节

1. **自研 PTQ 量化**：逐通道对称权重 + 非对称激活，SiLU 负半轴按精度裁剪查表——INT8 只掉 0.04 个 mAP 点。
2. **不信自家模拟器**：用 ONNX Runtime 的独立实现做裁判，1066 万个累加元素 0 误差；requant 电路对参考实现穷举 1.1 亿样本验证。
3. **先算后做**：搭了一个零拟合性能模型，预测每层耗时后再动刀改 RTL——模型预测 359.8 ms，板测实测 361.2 ms，偏差 -0.4%。
4. **一颗 DSP 干两颗的活**：DSP48E1 内打包两组 INT8 乘法，把 MAC 资源直接砍半。
5. **找到真瓶颈**：ARM 侧胶水卡在逐 lane 浮点除法（VDIV）上而不是访存上，换成 Dekker 拆分倒数后胶水提速 20%，输出逐位不变。

## 我们没做到的（诚实清单）

- 4.89 FPS 离 25 FPS 实时还有距离。剩余大头是 ARM 胶水（已列为下一轮"胶水算子上 PL"的优化对象，见 `docs/next_round_optimizations.md`）。
- 128 路并行方案因时序裕量不足放弃，锁定 64 路。
- 3 MB 权重放不进 0.6 MB 片上 BRAM（物理不可行），走 DDR 流式，访存仍是优化空间。
- mAP 口径为 300 张评估子集，非完整测试集。

## 自己跑一遍

```bash
# 1. 量化导出（生成权重表与硬件参数）
python scripts/pl_quant_export.py

# 2. HLS 引擎：仿真 + 综合（65 层向量自动对拍）
vitis_hls -f accel/run_engine.tcl

# 3. 生成位流（综合 + 实现 + write_bitstream，时序门内置）
vivado -mode batch -source deploy/pl/build_engine.tcl

# 4. 部署到板子并跑整网板测
bash deploy/pl/engine_deploy.sh

# 5. PC 上位机（选）：图片列表 → 板端检测 → 叠框导出
python host/app.py --host <板IP> --port 5000 --dir data/xxx
```

## 目录导览

| 目录 | 内容 |
|---|---|
| `accel/` | HLS 卷积引擎：`conv_engine.cpp`（64 lane × KP 双乘网格、行缓冲、requant）、`pl_requant.h`、逐位对拍 testbench、HLS 运行脚本 |
| `scripts/` | PTQ 量化导出（`pl_quant_export.py`）、逐位精确模拟器（`pl_int8_sim.py`）、独立裁判（`check_ort_conv.py`、`check_requant_exhaustive.py`）、周期模型（`EngineModel.py` / `EngineSweep.py`）、板测对拍（`check_pl_full.py`） |
| `deploy/pl/` | Vivado 构建（`build_engine.tcl`，内置资源/时序门）、实现诊断（`diag_impl.tcl`）、板级启动与 PCAP 载入 |
| `deploy/zynq/` | 板端应用：`ir_infer.cpp`（服务/实时模式）、`pl_full.cpp`（整网编排 + NEON 胶水 + DFL 尾部）、交叉编译说明 `BUILD.md` |
| `host/` | PC 上位机：`live_view.py`（Tkinter 实时画面 + 警戒区）、`app.py`（批量叠框）、`protocol.py` |
| `export/` | ONNX 导出脚本与 INT8 层表（权重/参数二进制不入库，可重建） |
| `docs/` | 完整研发报告 `full_pl_report.md`、下一轮优化清单、板级启动记录、指标 JSON、演示 GIF |
| `train/` | 训练配方（person-only 微调、蒸馏） |
| `AGENTS.md` | 给编码代理的项目规则（工具链硬事实、对拍链、实现纪律） |

## 参与贡献

欢迎性能/面积优化、仪器、文档与移植类贡献。提交前请过一遍验证链（HLS 逐位对拍 → 独立裁判 → 板测门），详见 [CONTRIBUTING.md](CONTRIBUTING.md)；行为准则见 [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md)。

## 许可证

[MIT](LICENSE) © 2026 ujfadndna。模型权重、ONNX 与量化参数二进制不随仓库分发，由 `scripts/pl_quant_export.py` 从训练产物重建；ncnn（BSD-3）与 AMD 工具链为外部依赖。

## 引用

如需引用，请使用仓库右侧 "Cite this repository" 生成的 BibTeX（`CITATION.cff`）。

---

*状态：核心功能完成（RTL 2026-12 冻结），性能优化持续中——目标 143 MHz 与胶水算子上 PL。*
