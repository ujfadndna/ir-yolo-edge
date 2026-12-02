# 贡献指南（Contributing）

感谢你对本项目的兴趣。这是一个"每个数字都要能在板上复现"的硬件加速项目，所以贡献的门槛主要在**验证**而不是代码风格。

## 这个项目接受哪类贡献

- **性能/面积优化**：引擎（`accel/conv_engine.cpp`）的流水、并行度、存储映射；胶水算子上 PL（maxpool 流式模式）；帧级流水；升频。
- **仪器与验证**：对拍裁判、周期模型、板端探针、APM/timer 仪器位流。
- **文档**：报告勘误、英文 README、复现步骤在别的板子上的验证。
- **移植**：其他 Zynq-7000 板卡 / 其他 320×320 int8 模型（需要重新跑量化导出与逐位对拍链）。

## 开发环境

| 组件 | 版本 / 说明 |
|---|---|
| Vivado / Vitis HLS / Vitis | **2020.2**（构建脚本与 HLS pragma 行为均按此版本实测） |
| 器件 | xc7z020clg400-2（Zynq-7020，220 DSP48E1 / 140 BRAM36） |
| Python | `pip install -r requirements.txt`（onnx、onnxruntime、numpy、opencv、ultralytics 等） |
| 板端交叉编译 | Vitis 2020.2 自带 `arm-linux-gnueabihf-g++`；ncnn 需按 `deploy/zynq/BUILD.md` 交叉编译静态库（不随仓库分发） |
| 模型 | 权重、ONNX、量化参数二进制均不入库，由 `scripts/pl_quant_export.py` 从训练产物重建 |

## 验证链（提交前必须过）

1. **HLS C 仿真逐位对拍**：`vitis_hls -f accel/run_engine.tcl` → 65 层 `ERR=0`，`accel/run_engine_add.tcl` → `ENGINE_ADD_PASS`。
2. **独立裁判**：`python scripts/check_ort_conv.py`（ONNX Runtime MatMulInteger）→ `ORT_CONV_PASS`。
3. **原生 x86 整网回归**（改了 `deploy/zynq/` 时）：编译运行 `deploy/zynq/test_pl_full_native.cpp`，`scripts/check_pl_full.py` → PASS。
4. **有板子时**：`bash deploy/pl/engine_deploy.sh` → `ENGINE_BOARD_PASS`、`PLFULL_BOARD_RUN_OK`，`check_pl_full.py` 的 out0 门 PASS、mAP 不低于基线。
5. **Vivado 实现四道门**（改 RTL 时）：`build_engine.tcl` 内置资源门；布局后 `deploy/pl/diag_impl.tcl` 看 RQS；WNS ≥ 0。

## 提交 Pull Request

1. Fork → 新分支 → 改动 → 跑上面的验证链。
2. PR 描述里给出**实测数字**（csim 结果、csynth 资源、板测 ms/FPS、与改动前的差值），而不是"应该更快"。
3. 一次 PR 只做一件事，便于归因；性能改动附上对照基线的提交号。

## 报告问题

- Bug：请用 Bug report 模板，附上工具版本、板卡型号、完整日志（`build/*.log`）、复现命令。
- 性能不符预期：附上 `PLFULL_OPTIME=1` 的逐算子拆分与 `engine_driver` 的逐层数据。
- 提问请开 Discussion 或 Issue（标注 question），不要在 closed issue 里追评。

## 行为准则

参与本项目即表示同意遵守 [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md)（Contributor Covenant 2.1）。
