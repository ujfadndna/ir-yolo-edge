# 全量 PL 加速器：YOLOv8n 整网 64 卷积异构实现报告

状态：**S6 性能攻关进行中（12-02 深度版：位流 B 板测 PASS，整帧 540 ms / FPS 1.85，对 fp32 ncnn 2.48×；RTL 冻结 12-05）**
日期：2026-12-02　分支：`feat/full-pl-accelerator`
迭代台账：`.memory/optimize_outcomes.md`（8 轮实验）；12-01/12-02 深度版见 §10 与 `build/instrument/PROOF.md`

> **刻度更正（12-01 深夜）**：§1–§9 为 50 MHz 口径下写成的历史记录。板端 FCLK0 实为 50 MHz（DIVISOR1 启动残留 ÷2），已修复（提交 0576a3c）。本文件 §0 的性能数字已按 100 MHz 更新，§1–§9 的拍数/收益预估均需 ÷2 读，以 §10 为准。

---

## 0. 结论摘要（2026-12-02 更新）

- 单层 PoC（v8）板测：8.25 ms（50 MHz 口径；@100 MHz 约 4.1 ms，未重测）。
- 本轮把引擎泛化并覆盖**全部 63 个 PL 卷积**（拆分后 65 次调用），csim 对模拟器 golden **65 层 0 误差 / 3,554,100 元素**。
- **整帧 540.4 ms / FPS 1.85**（bitstream B，12-02）：conv 311 + glue 176 + quant 14 + tail 39；vs ARM fp32 ncnn 1340 ms → **2.48×**；mAP50 板端 = 模拟器 = 0.3312，out0 与基线逐位相同。
- 7z020 资源终值：**DSP 90/220（41%）、BRAM 123.5/140、LUT 57.7%、WNS +0.303 @100 MHz**。
- 引擎 3.25 GMAC/s，**0.072 GOPS/DSP**（同芯片文献及格线 0.07 已站上；Zhai 2023 的 0.29 仍差 4×）。
- conv 311 ms 构成（零拟合模型，rms 0.26 ms）：MAC 地板 201（65%）· 逐像素排水+胶水 56（18%）· 访存 48（15%）。

## 1. 瓶颈定位

- 板端基线：ARM 双 A9 跑 ncnn fp32 **1.34 s/帧（0.66 FPS）**，推理占整帧 96%（S0 板测）。
- 计算量分布：ONNX 实测 **1.010 GMAC / 64 卷积**，占整网计算量 99%（`pl_quant_export.py` 输出 TOTAL_MAC=1,010,208,000）。
- 单层 PoC 证明"oc 展开 + K 流水 II=1 + 块突发"模式有效，但样板间形状写死、无偏置/量化回写/激活——整网没接。
- HP 带宽实测 **359 MB/s**（分离 HP0/HP1 各走独立 1→1 互联；PoC 三口挤一个 3→1 只有 124 MB/s，S1b 探针 CSV）。
  I/O 地板 ~33 ms ≪ 算力地板 158 ms → **确认算力受限，不是带宽受限**。

## 2. 预算账（先算后做，逐项被实测修正）

| 项 | 计划值 | 实测/修正 | 来源 |
|---|---|---|---|
| 算力天花板 | 64 路 @100 MHz = 6.4 GMAC/s → 158 ms 地板 | 未变（LANES 锁 64，时序门 ≥+0.5ns 未达 +1.5ns，不升 128） | S3a 板测 |
| PoC 效率 | 25%（0.79 GMAC/s） | 引擎化后目标 50–65% | 本轮 |
| DDR 流量 | ~7.7 MB/帧 | 权重 3.09 MB + 激活 9.6 MB 窗口 + scratch 51 KB；流量随分块策略 | 导出输出 |
| 量化 | ORT int8 掉 1.15 pt | **改自做 PTQ：mAP50 0.4700 vs fp32 0.4750，掉 0.50 pt**（300 张 seed42） | S2 导出日志 + gateA_summary.json |
| 资源 | DSP ≤160 / BRAM ≤120 tiles | 见 §4 迭代史 | 探针/placed rpt |

## 3. 异构划分

- **64 个卷积全上 PL**（int8），ARM 只做搬砖：add/concat/maxpool/resize（~1% 计算量）+ DFL/解码尾部。
- fp32 ncnn 路径原样保留，`--pl` / `--pl-full` / 默认三模式一键切换（`ir_infer.cpp`）。
- 分块规则：小张量层权重驻留+输入流式；大张量层 Cout≤32 一个 oc tile 覆盖；3×3 按整行处理（4 行循环缓冲，槽位 iy&3，s1/s2 都 1× 输入流量）。
- 拆分：cin=256 的 3×3 头层（cv2.2.0/cv3.2.0, K=2304）拆两次 cin=128 + **int32 部分和走 DDR**（acc_buf 与 in 共 gmem0 口），加法精确可结合 → 模拟器数学零改动。

## 4. 资源约束：三轮资源战迭代史（全部有报告背书）

| 轮 | 改动 | LUT | BRAM_18K | DSP | 判定 |
|---|---|---|---|---|---|
| 0 基线 | out_buf 字节版 BRAM | 71150❌ | 319❌ | 132 | 双超 |
| 1 | 512 bank LUTRAM | **103058**❌ | 193✅ | 132 | 字节级读出 mux 吃 62K——教训：小而多 LUTRAM + 宽读出 = LUT 灾难 |
| 2 | 64b 打包字 + RMW | 66350❌ | 449❌ | 132 | 大 mux 消灭；但拼接双读 → 存储复制 |
| 3 | 行对齐存储 + DEPENDENCE | 70766❌ | 321❌ | 133 | out_buf 地板：64 bank×64b ≥ 128 片 |
| 探针 | Vivado synth 实测 | **47987✅** | 139.5 tiles❌99.6% | 213 | **HLS 估算 LUT 虚高 48%；DSP 被 Vivado 自动吸进 DSP48** |
| 6 | K_MAX 2048 + acc_mode 拆分 | — | 257 估算✅ | — | BRAM −64 片达成；csim 全对 |
| 6b | 新 RTL 探针 | 57358❌ | 123.5✅ | 198 | mode 分支 + 第 4 口适配器 +13.7K |
| 7 | **RQ 8→4** | **42193✅ 79.3%** | 123.5✅ | 205✅ | **三门全绿** |

关键教训（详见台账）：
1. **HLS 报告是预报不是实测**：LUT 虚高 48%、DSP 反向低估（32×32 乘法 Vivado 自动进 DSP48）——判定必须以 synth/impl 探针为准，csynth 只做 II/功能快速回归。
2. BRAM 估算几乎精确（存储原语确定性）。
3. 2020.2 对 static inline 函数内 BIND_OP 静默丢弃（round 4，已回退）。

## 5. 引擎微架构（accel/conv_engine.cpp）

- MAC：64 lane oc 展开 + ic/ky/kx 三重嵌套 K 流水（避免运行时除法毁 II=1），DSP48 mac_muladd ×128。
- requant：**RQ=4** 串行排出（gemmlowp 舍入 + 逐通道 Q31 乘子/移位 + SiLU 256 项 LUT）。
- out_buf：**行对齐 64 位打包字** `[64][80]` BRAM，RMW 写入（DEPENDENCE inter false 保 II=1），整字读出发 gmem2（64 位字匹配 HP 口原生宽度）。
- 输入：1×1 整块驻留（IN_MAX 57344B）或按行块流式；3×3 四行循环缓冲。
- acc_mode：0 正常 / 1 写 int32 部分和（256b 字，像素 p→8 字）/ 2 读回累加后 requant。
- 寄存器映射按生成的 `ADDR_*` 实锤（标量 8 字节一对，acc_mode@0x40 … p_off@0xc0），驱动与编排器一致。

## 6. 量化与精度口径

- 自做 PTQ（复用标定读取：letterbox+RGB+/255，300 张 seed42），权重逐通道对称、激活非对称。
- SiLU 负半轴按输出精度 clip（步长细 3 倍，硬件零代价）；Concat 不共域（A/B 实测 mAP 同）由 ARM 带 requant 拷贝；Split/MaxPool/Resize 共域免费。
- 拆分层不改变量化域：int32 加法精确可结合，golden 不变。
- 逐位精确链：模拟器（pl_int8_sim）→ csim 向量（真实图片中间张量）→ 板端对拍，三层同一格式。

## 7. 时序

- 综合探针 WNS −2.12（RSi→icmp，非驻留 1×1 地址链）——**post-place 实测轨迹 −0.33→−0.19**，综合估计悲观 10 倍。
- 默认指令 route 在 88% BRAM 拥塞下 70 分钟未收敛（中断两次：harness timeout 误杀 1 次、重启断点 1 次）。
- **AggressiveExplore 重启后 5 分钟进入 timing optimization**【终值待布线完成】。

## 8. 诚实取舍

- 128 路：时序门（≥+1.5ns 才升）未达，锁定 64 路。
- int8 权重常驻 PL：7020 BRAM 0.6 MB < 3.09 MB，物理不可行，走 DDR 流式。
- WP486 双 MAC：DSP48E2 专属，7020 是 E1，不适用。
- 若 S5 板测不过：按兜底阶梯降级（L1 热点子集 / L2 PoC+预算账），叙事仍完整。
- 每个数字的来源：本文件 §引用的日志/报告路径 + `.memory/optimize_outcomes.md` 的 8 轮记录 + 独立提交链（06cba96 → 0270f45 → 3ea8b1d → cb42f08 → 6da9f5b）。

## 9. 复现命令

```bash
# HLS：csim + csynth（65 层向量自动对拍）
vitis_hls -f accel/run_engine.tcl                      # HLS_SKIP_CSIM=1 跳过 csim
python scripts/pl_quant_export.py                      # 量化导出（表 + 参数 npz）
python scripts/gen_engine_vectors.py                   # 65 条板级对拍向量
python scripts/gen_board_blob.py                       # 板端 blob/ops
python scripts/gen_pl_full_case.py                     # 10 图整网用例
# 位流（综合+实现+write_bitstream，WNS 门内置）
vivado -mode batch -source deploy/pl/build_engine.tcl
# 部署 + 板测（S4 逐层 + S5 整网）
bash deploy/pl/engine_deploy.sh
```

---

## 10. 12-02 深度版性能攻关（先证明尺子准，再按模型动刀）

**方法论**：仪器 + 零拟合模型 + 独立裁判先于动 RTL；每刀先在模型里出数字，改完由三源证明。完整证据索引：`build/instrument/PROOF.md`。

### 10.1 独立裁判（不是自家模拟器）
- ONNX Runtime `MatMulInteger`（独立 im2col）对 65 层 int32 累加：**1066 万元素 0 处不等**（`scripts/check_ort_conv.py`）。
- RTL requant 逐行转写对 `plq.requantize`：**1.1 亿样本 0 处不等**；与真 gemmlowp 仅 8 处 ±1 码（向零截断 vs floor，设计已知；`scripts/check_requant_exhaustive.py`）。

### 10.2 一手证据改写认知
`report_utilization -hierarchical`（首次跑）：**192 个 DSP 里只有 48 个在做卷积**，~96 个是 FSM 索引乘法（`ic*STin`、`oy*RSi`、`goc*ST`…）被吸进 DSP48——第 11 轮把 LANES 降到 48 的"三重高压"里 DSP 那一重由此而来。

### 10.3 位流 A（C1+C2+C3）：conv 547 → 361 ms
- **C1 DSP 节食**：像素/块/tile 级约 20 处索引乘法改增量寄存器；每层一次的 10 个常量乘法改 32 拍移位加 `mul32u`。k=1/k=3 统一为一个 MAC 环（原两分支 MAC 不复用 → 96 个）。HLS DSP 列表恰为 64 个 `mac_muladd`。
- **C2 LANES 48→64**：模型预测 MAC 地板 310→199（96 路只再省 3 ms 却超 BRAM）。导出器 `LANES=64`，96 tile。
- **C3 RQ 2→4**：排水 35→28 拍/像素。
- 板测：**361.2 ms**（模型 359.8，**−0.4%**），DSP 98，WNS +0.309。

### 10.4 C6 ARM 胶水（零位流）：除法是算力瓶颈，不是访存
微基准说非缓存 arena 慢 5×，但板测 glue 在 uio/wc/cache 三种映射下 210 ms 纹丝不动（cache 模式维护正确、输出逐位同）。真凶：逐 lane `VDIV.F32`（21 拍/lane）。**Dekker 拆分倒数**（双精度 1/so 拆 hi+lo，`v*hi+v*lo`，精度 2⁻⁴⁶）替换全部除法 → glue 210→176、quant 24.7→14.1，**out0 逐位不变**。剩余 176 ms 为 NEON 转换/算术吞吐（~11.7 拍/元素）。

### 10.5 位流 B（F1+F4+F5）：conv 361 → 311 ms
- **F1 权重 tile-major**：导出器/模拟器/ORT/mock/引擎五处同步，每 tile 的 K×2 字连续 → m_axi 可变长突发；权重字 **36.3 → 9.3 拍**。
- **F4/F5 装载环扁平化**：行装填/预载的 ic 外层并入同一流水（块内计数回卷跳址），读时延重叠；lfw 30.4→12.8、inw 14.7→10.6。
- 踩坑：扁平化权重环 `w[(i%2)*32+b][i/2]` 两下标皆随 i，HLS 保守串行化 **II=31** → 按奇偶拆 bank 半区 + `DEPENDENCE inter false` → II=1。
- 板测：**311.1 ms**，DSP 90，WNS +0.303，TNS 0，DRC/方法学关键警告 0。

### 10.6 剩余结构与下一轮
conv 311 = MAC 地板 201（64 路 @100 MHz，接近结构地板）+ 逐像素排水/胶水 56 + 访存 48。整帧 540 里 **ARM glue 176 ms 已成最大单项（33%）**。
下一轮优先级：① **胶水算子上 PL**（add/concat/maxpool/resize 的 requant 本质与引擎排出级同形，64 元素/拍，176→~5 ms）；② 升频（关键路径 9.70 ns，需 −23%，先 RQS）；③ 排水与 MAC 重叠（F3，56→~15）；④ 空 lane 浪费（lanes 重打包）。双 MAC 打包仍在其后。
