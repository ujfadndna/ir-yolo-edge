# 下一轮优化选项清单（2026-12-02 重标：100 MHz 真刻度，位流 B 之后）

> 目的：给下一轮（12-05 冻结后）的引擎性能攻关提供可直接立项的选项。
> 本文每个数字标注来源：**实测** = 板上/工具产物有据可查；**推算** = 模型拟合或文献外推。
> 现状基线见 `docs/full_pl_report.md` §10 与 `build/instrument/PROOF.md`。
> **12-01 刻度更正**：旧版全部拍数/收益按 100 MHz 假设写成，而 PL 实跑 50 MHz——所有"拍"类数字 ÷2 才是真值；本文已重写。

## 0. 当前基线（2026-12-02，实测，位流 B）

| 项 | 数值 | 来源 |
|---|---|---|
| 整帧 | **540.4 ms（FPS 1.85）**；vs fp32 ncnn 1340 → 2.48× | build/engine_deploy_bitB.log |
| conv（65 层 PL，64 路 @100 MHz） | **311.1 ms**，3.247 GMAC/s | S4 CSV |
| glue / quant / tail（ARM） | 176.1 / 14.1 / 38.9 ms | 同上 |
| conv 构成（零拟合模型 rms 0.26 ms） | MAC 地板 **201**（65%）· 逐像素排水+胶水 **56**（18%）· 预载 25 · 行装填 14 · 权重 9 | scripts/EngineModel.py 重标 |
| 引擎资源/时序 | DSP **90**/220 · BRAM 123.5/140 · LUT 57.7% · WNS +0.303 @100 MHz | impl_1 报告 |
| 每 DSP 效率 | **0.072 GOPS/DSP**（50 MHz 时 0.009 → 100 MHz 0.019 → A 0.032 → B 0.072） | 实测推算 |

**同芯片（XC7Z020 级）文献对照**（GOPS/DSP）：0.003（YOLOv4-Tiny 滑窗）→ **0.07（YOLOv3-Tiny 160DSP@100MHz）← 本轮已站上** → 0.437（YOLOv3 im2col+GEMM @230MHz，Zhai 2023）。差距 4× 来自通用单 FSM 引擎结构（折叠/数据流是下一轮结构题）。

---

## A. 胶水算子上 PL（新首选：整帧最大单项 176 ms → 预计 ~5 ms）

- **原理**：add / concat-with-requant / maxpool / resize 的算术与引擎排出级同形（`(x−z)·s/s' + z'` 即 requant），引擎已有 64 lane requant 流水（RQ=4）与 BRAM 行缓冲。给引擎加 elementwise 模式（源 1/2 张量地址 + 缩放参数），64 元素/拍 → 10M 元素 ≈ 1.6 ms。
- **实测依据**：C6 已证胶水与访存无关、VDIV 换倒数乘后仍 176 ms（NEON 转换/算术吞吐 ~11.7 拍/元素）——ARM 侧已到结构地板。
- **工作量/风险**：中。引擎新增 FSM 路径（不碰 MAC/排水），导出器 ops 表增加引擎可执行标记，`pl_full.cpp` 跳过已上 PL 的胶水。对拍链不变（模拟器是裁判）。预计整帧 540 → **~370 ms（2.7 FPS，3.6×）**。
- **前置**：无。冻结后第一刀。

## B. 升频 100 → 133 MHz（conv 311 → ~235，−25%）

- **现状**：WNS +0.303（关键路径 9.70 ns），133 MHz 需 7.5 ns → **要砍 23%**；HLS 自估 7.808 ns 也不达标。关键路径已从 acc_buf 读回链变为引擎内 phi（mux）逻辑。
- **做法**：先 `report_qor_suggestions`；结构上缩短 mux 链（统一 MAC 环的 idx 三路选择、ic 递归条件更新）。引擎核独立时钟 + CDC（HP 侧留 100 MHz）。备用手段清单见 `.memory/HANDOFF.md`。
- **预期**：全部"拍"类收益 ×1.33；若胶水已上 PL，整帧 ~300 ms。

## C. 排水与 MAC 重叠（F3：56 → ~15 ms）

- 逐像素排水 28 拍 + 胶水 28 拍：acc 双缓冲，当前像素排水与下一像素 MAC 并行。**高风险**（像素环含 4 个异 trip 内环，HLS 无法直接 II=1 合并），必须 impl 裁决。RQ=8 可先拿 −8 ms（LUT +15K）。

## D. 空 lane 浪费与 lane 重打包（MAC 地板 201 中的 ~20 ms）

- 64 路下 cout∈{16,32} 的层各占 1 tile，分别浪费 48/32 个 lane；但它们的 MAC 地板很小（L0 全层仅 7 ms）。重打包收益上限 ~20 ms，低于 A/B/C。

## E. 结构性大项（更远）

- **FINN 式按层折叠/数据流**：同芯片 Zhai 2023 用 im2col+GEMM 闭到 230 MHz、0.29 GOPS/DSP——差距在结构，不在参数。
- **DSP48E1 双 int8 MAC**：无损打包对共享-x 的卷积不可行（交叉项），文献方案有损或依赖预加器对称；本轮已证明先拿回浪费的 96 个 DSP 比这条路便宜得多。
- **Winograd 3×3 s1**：与逐位对拍链冲突，慎重。

---

## 验证工具箱（本轮已建/未建）

| 工具 | 证什么 | 状态 |
|---|---|---|
| ORT `MatMulInteger` 逐层裁判 | int32 MAC 独立实现逐位相等 | **已建**（scripts/check_ort_conv.py，1066 万元素 0 差） |
| requant 穷举裁判 | RTL == plq；与 gemmlowp 差异量化 | **已建**（check_requant_exhaustive.py） |
| `scripts/EngineModel.py` | 零拟合周期预测（A −0.4%，B rms 0.26 ms） | **已建** |
| `report_utilization -hierarchical` | DSP/LUT 去向（per-lane 系数） | 手工跑通，未固化脚本 |
| AXI Performance Monitor + ILA | HP 口事务/时延直方图 | **未做**（本轮访存归因改由模型重标完成） |
| cosim TB 深度修复 | 65 层 RTL 精确周期 | **未做** |
| A9 PMU / perf | glue 的 cycle 与 dcache miss | 未做（glue 已定性为算力受限） |

## 一手文献清单（不变）

- Kalali & van Leuken, arXiv:2104.02162；Lee et al., TCAD 2019；Véstias et al., FPL 2017；Kim & Kim, Sensors 25(20):6359, 2025；Zhai et al., Sensors 23(4):2208, 2023（doi:10.3390/s23042208）；WP486；UG479 / UG585 / UG1399 / PG037；FINN（github Xilinx/finn）。
