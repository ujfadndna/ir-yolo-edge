# 下一轮优化选项清单（2026-12-01 调研 + 第 12/13 轮诊断沉淀）

> 目的：给下一轮（12-07 交付之后）的引擎性能攻关提供可直接立项的选项。
> 本文每个数字标注来源：**实测** = 板上/工具产物有据可查；**推算** = 模型拟合或文献外推。
> 现状基线见 `docs/full_pl_report.md`（S6 报告）与 `.memory/optimize_outcomes.md`（逐轮台账）。

## 0. 当前基线（2026-12-01，实测）

| 项 | 数值 | 来源 |
|---|---|---|
| 整帧 | 1406.6 ms（FPS 0.71） | engine_deploy 板测 AVG_MS |
| conv（65 层 PL） | 1149.7 ms | S4 逐层 CSV |
| glue/quant/tail（ARM） | 192.9 / 24.7 / 38.9 ms | Task4 NEON 后板测 |
| conv 结构地板 Σ P·K·t | 309.8 ms（占实测 26.9%） | 控制器按 CSV 复核，与 Task5a 一致 |
| 部分 tile 空 lane 浪费 | 99.4 ms | 同上（`Σ(P·K·t·(1-cout/(t·48)))`） |
| sdiv + 排水合计 | ~92 ms | Task5a 静态调度 |
| **无静态机制的黑洞** | **~439 ms**（每像素 187 拍 vs 静态 106；MAC 有效 2.06 拍/ic vs 承诺 1.0） | Task5a 65 层 NNLS 拟合（rms 1.84ms） |
| 引擎资源/时序 | DSP 195/220、BRAM 99.5/140、LUT 28.6K、WNS +0.224 @100MHz | impl_1 报告 + engine_build_status.txt |
| 每 DSP 效率 | 0.009 GOPS/DSP | 实测推算 |

**同芯片（XC7Z020 级）文献对照**（GOPS/DSP）：0.003（YOLOv4-Tiny 滑窗）→ 0.07（YOLOv3-Tiny 160DSP@100MHz）→ **0.437（YOLOv3 im2col+GEMM @230MHz，Zhai 2023）**。修正到 10 GOPS 量级是"及格线"，本表选项 A+B 是超过它的路径。

---

## A. DSP48E1 双 int8 MAC 打包（天花板 ×2，下一轮主菜）

- **原理**：WP486 的 SIMD 双 int8 模式确实 E2 专属，但其**拼接+移位双乘模式在 DSP48E1（25×18）上成立**——A/B 口各拼两个 8-bit 操作数，交叉项经位规划消去。
- **一手证据**：
  - Kalali & van Leuken, arXiv:2104.02162 §II-C：引述 WP486 每 DSP48E1 两个 8×8 乘法（限 8-bit）；自研权重操纵法 **8-bit 权重 3 乘/DSP @250MHz（ZC706），DSP 省 66.6%**，Alexnet/VGG 精度损失 <±0.4%。
  - Lee et al., TCAD 2019 "Double MAC on a DSP"：双 MAC/DSP，每 MAC 仅 +11 LUT +12 FF。
  - Véstias et al., FPL 2017：25×18 双乘点积拆分方案。
- **预期收益**（推算）：MAC 天花板 48×100 → 96 lane 等效 @100MHz = **×2**；配合 lane 重新打包（见 C），conv 结构地板 310→~160ms。
- **工作量/风险**：高。重写 MAC 阵列 + 权重布局（导出器 `pl_quant_export.py` 配套改）+ 时序重新收敛（进位链更密）。**对拍链不动**：模拟器是数学口径，引擎怎么打包都受它裁判。
- **前置**：本轮 Task5b 位流（除法器/装载批化）落地后再动，避免两个变量混在一轮里。

## B. 引擎核升频（×1.3-1.5，先修结构再重估）

- **原理**：100MHz 是 FCLK0 的选择。同芯片已发表 230MHz（Zhai 2023, doi:10.3390/s23042208，XC7Z020 YOLOv3 im2col+GEMM，62.9 GOPS）。
- **本轮否决原因（证据）**：csynth 自身估计 7.808ns = 128MHz，连 HLS 估计都过不了 133MHz 周期——但这是**当前 RTL** 的估计。除法器消除（净表 5 个 sdiv，源码 4 点：conv_engine.cpp L104/L169/L170/L190）与 FSM 走拍削减会缩短关键路径，**修完结构后 133-150MHz 值得重估**。
- **做法**：AXI/HP 侧留 100MHz，引擎核独立时钟 + CDC（异步 FIFO 或双拍同步器）；fclk 出两路。
- **预期收益**（推算）：×1.33-1.5，与 A 相乘。
- **风险**：拥塞历史不佳（12 轮时序战，DSP 88.6%）；备用手段清单见 `.memory/HANDOFF.md`（RQS 两遍流、force_replication、fanout_opt、DSP floorplan）。

## C. Lane 打包与部分 tile 浪费（实测 99.4ms）

- **现状**：cout 不足 48 的层（16/32/64 通道常见）每 tile 浪费 32/16 个 lane；1×1 大通道层 cin=128 时 t=3，第三 tile 仅 32 lane 有效。
- **选项**：
  1. **LANES 改 32 或 96（配 A）**——重新对全部 65 层算浪费矩阵再定（写个脚本对层表遍历即可）；
  2. **导出器侧通道重排**：把小通道数的相邻 conv 输出并在同一 tile 组（层表已有 wstride 分段机制，改的是打包不是引擎）——收益取决于层形状，先做遍历分析；
  3. **可变有效 lane 提前退出**：省不了周期（MAC 是 lane 并行，K 拍数不变），只有 A/C1 能救，勿再走这条。
- **预期收益**（实测浪费折算）：99.4ms 中可回收 50-80ms（取决于方案）。

## D. 访存系统：先归因再动手（依赖 cosim 探针结论）

- **现状**：~439ms 黑洞未定归属。判别探针（cosim 抽象访存 vs 板端）正在跑；判读规则：cosim≈静态≪板端 → 访存系统病；cosim≈板端 → 引擎内部病。
- **若访存病**（候选，按性价比排序）：
  1. `num_read_outstanding` 8→16/32、burst 64 字已够看 HP 互联实际吞吐；
  2. 非驻留 3×3 行装载**批化/预取双缓冲**（当前 per-pixel 装载 3 行，IN_MAX=57344 框死驻留集）；
  3. IN_MAX 扩容（BRAM 余量 99.5/140，可加 ~28 tile≈+30KB）让更多层驻留；
  4. **插 AXI Performance Monitor IP + ILA**（各一次位流）拿 HP 口时延直方图与 stall 波形——下一轮的标配工具，本轮没插是盲区。
- **若引擎内部病**：FSM 逐拍走（Task5a ①桶）→ 外层循环展平/块级流水；排水重叠 F3。

## E. ARM 侧剩余地板（glue 193ms 的构成，实测口径）

- **已定位**：逐 lane `VDIV.F32`（A9 非流水化除法）+ **UIO 非缓存 arena 访问**（无写合并，每字节直落 DDR）。
- **选项**：
  1. **cached 暂存 + `__clear_cache` 刷行**：块算在普通内存、一次性刷进 UIO 区（ARM32 Linux 用户态 `__clear_cache(start,end)` 可用；HP 非一致性靠显式刷行解决）。预期 glue 193→<100ms（推算），风险中：需验证刷行与 PL 读的时序安全；
  2. 除法换算术：so 为 2 的幂时移位（仅个别层命中），或接受倒数乘的 ±1 码漂移（需重新过 mAP 门，不建议）;
  3. tail DFL 的 expf/softmax NEON 化（38.9ms → ~10ms，推算）；
  4. 顺手修：`deploy/zynq/CMakeLists.txt` 的 test_pl_full 目标加 `-mfpu=neon`（Task4 concern 3，当前编 scalar 分支，慢但正确）。
- **另**：检测头分支重叠调度（PL 算 A 分支 conv 时 ARM 做 B 分支 glue）——编排层改动，收益上限 ~40%（P3-P5 三分支并行段占比），风险低。

## F. 结构性大项（更远）

- **SDMM 3 乘/DSP**（Kalali）：权重按 2^s·(1+2^n·MW) 操纵 + 近似表，需权重预处理管线，精度门重过；收益再 ×1.5（叠加 A）。
- **Winograd 3×3 s1**（×2.25 FLOP）：int8 域累加位宽/量化误差需重过逐位门，与现有逐位对拍链冲突，慎重。
- **padding MAC 跳过**：3×3 s2 小分辨率层 20-36% MAC 花在补零；条件已有（引擎内 `iy/ix 边界判断`），改成跳过可省 MAC 拍——注意与逐位对拍兼容（补零项贡献 z_in·w，需折进 bias 才能跳）。
- **L1 兜底的真相**（本轮推演，12-04 决策用）：L1（热点子集回 fp32 ncnn）在本引擎效率下的收益 ≈ 全 PL（两者每 MAC 效率同源），**不是**原计划预期的 1.5-2× 救生艇——除非 A/B 先落地。

---

## 验证工具箱（下一轮标配，调研问题 4 的答案）

| 工具 | 证什么 | 成本 |
|---|---|---|
| **AXI Performance Monitor IP** | HP 口真实吞吐/时延直方图，带宽声明不再靠软件计时 | 插 BD 一次位流 |
| **ILA 挂 HP 握手** | 单层 start→done 波形级 stall 归因（MAC 停 vs 总线停） | 同上，可与 APM 同次 |
| **A9 PMU / perf** | glue/quant 的 cycle 与 dcache miss 硬计数 | 0（板上已有 perf 或装 busybox perf） |
| **ORT QLinearConv 逐层对拍** | 独立第三方 int8 语义裁判（现在只有自研模拟器单一裁判） | python 脚本，0 成本 |
| **gemmlowp 参考实现** | requant 数学（multiplicative rounding）官方口径验证 | python 对拍 |
| **GOPS/DSP 文献锚点** | 引擎效率等级外部背书（本文 §0 表） | 0 |

## 一手文献清单

- Kalali & van Leuken, *Near-Precise Parameter Approximation for Multiple Multiplications on A Single DSP Block*, arXiv:2104.02162 —— WP486 双乘引述、SDMM 3乘/DSP@250MHz（ZC706）。
- Lee, Kim, Nguyen, Lee, *Double MAC on a DSP*, IEEE TCAD 38(5), 2019 —— 双 MAC/DSP +11 LUT+12 FF/MAC。
- Véstias et al., *Parallel Dot-Products for Deep Learning on FPGA*, FPL 2017 —— 25×18 双乘拆分。
- Kim & Kim, *Design and Implementation of a YOLOv2 Accelerator on a Zynq-7000 FPGA*, Sensors 25(20):6359, 2025（doi:10.3390/s25206359）—— §4.3 同芯片对照表（含 Zhai 2023 230MHz/62.9GOPS）、HP0+HP2 选择依据（HP0/HP1 共享互联路径，UG585）。
- Fu et al., *Deep Learning with INT8 Optimization on Xilinx Devices*, WP486 —— 拼接式双乘原始出处（SIMD 模式 E2 专属勿混淆）。
- Xilinx QNN-MO-PYNQ / BNN-PYNQ（github）—— 官方 7020 量化网络 dataflow 加速器参照。
- UG479（DSP48E1）/ UG585（DDRC 仲裁、HP 口、A9 NEON/PMU）—— 硅片一手定义。
