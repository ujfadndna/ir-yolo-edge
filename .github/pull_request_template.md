## 改了什么 / What

<!-- 一两句话说明改动与动机 -->

## 为什么 / Why

<!-- 对应的 Issue、模型/报告依据、根因分析 -->

## 验证 / Verification（请填实测数字）

- [ ] HLS csim 65 层逐位 `ERR=0`（`accel/run_engine.tcl`）；add 路径 `ENGINE_ADD_PASS`
- [ ] 独立裁判 `ORT_CONV_PASS`（`scripts/check_ort_conv.py`）
- [ ] 原生 x86 整网回归 PASS（改了 `deploy/zynq/` 时）
- [ ] csynth 资源 / II：（DSP / BRAM / LUT / II 违例数）
- [ ] Vivado：资源门 `UTIL_GATE` 通过、`TIMING_WNS ≥ 0`（改了 RTL 时）
- [ ] 板测：（conv / glue / 整帧 ms、FPS、out0 门、mAP）

<!-- 与改动前基线的差值 -->
