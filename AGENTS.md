# AGENTS.md — D:/Yolo_Red（Zynq-7020 全 PL 加速器）

本文件只做路由与铁律。详细工作流在官方技能库里，按需用 `skill` 工具加载，不要预先全读。

## 硬事实

- 工具链全是 **2020.2**：`D:\Xilinx\Vivado\2020.2\bin\vivado.bat`、`D:\Xilinx\Vitis_HLS\2020.2\bin\vitis_hls.bat`、`D:\Xilinx\Vitis\2020.2\bin\xsct.bat`。`xsct` 必须经 `cmd /c xsct.bat` 调用。
- 器件 **xc7z020**：220 个 DSP48E1（25×18）、约 0.6 MB BRAM。INT8 2-MAC/DSP 的 SIMD（WP486）是 DSP48E2 专属，**本机不适用**。
- PL 构建脚本在 `deploy/pl/*.tcl`（`build_engine.tcl`、`build_preproc.tcl`、`jtag_boot.tcl` 等）。
- 技能库 = 官方 clone `D:\Xilinx\ross-ai-assistant`，由 `opencode.json` 的 `skills` 数组加载 50 个技能。**skill ID = 目录名**（frontmatter 的 name 只是显示名）。`hls-scripts` 是脚本库不是技能，直接读它的文件。
- 不要修改 clone 内文件（升级靠 `git pull`）；也不要把技能复制到 `.opencode/skills` 或 `~/.config/opencode/skills` —— 同一技能会向模型广告两次并互相抢名字。

## 铁律：不熟就先查文档

遇到不熟的 Tcl 命令、报错码、约束语法、IP 参数：**先 `vivado_doc_search`，再动手**。

- 默认收窄：`family=["zynq 7000"]`、`version=["2020.2"]`、`tool=["vivado design suite"]`。不加过滤会搜到 Versal 或 2024.x 语法，在 2020.2 上直接报无效命令。
- `limit` 从 5 起；证据不足就再补一次聚焦检索，不要一次拉大结果集。
- 每个结论引用返回片段的来源 URL。不要编造命令、参数、约束类型或实现套路；搜不到就说搜不到并换措辞重搜。

## 铁律：Vivado MCP 纪律

1. 开工先 `vivado_list_sessions`；有可复用会话就 `vivado_connect`（返回里有 `proxy_addr` 就一并传，走 stdin 直连更稳），别动辄 `vivado_start`。
2. `vivado_execute` **同一会话串行**，禁止并行调用；只有不同会话才可并行。
3. 长命令（`synth_design`/`place_design`/`route_design`/`write_bitstream`/`source`/`open_checkpoint`）返回 running 后：按命令量级 sleep，然后 `vivado_status` **查一次**。**禁止轮询** —— 重复调用只返回节流的缓存响应。`is_command_running=false` 后看 `last_completed_code`（0 成功，null 结果未知）。
4. 请求被取消或超时 → 先 `vivado_status` 确认命令是否仍在跑，再决定重试；**不要直接重发 execute**。
5. 报错先 `vivado_log_messages`（execute 正忙时也能调，直接读 log 文件），要回溯再 `vivado_history`。
6. 收尾 `vivado_stop`；僵死会话与孤儿进程用 `vivado_cleanup`（只杀 MCP 自己启动的进程，不动手动开的 Vivado）。

## 路由：症状 → skill ID

命中下表就先用 `skill` 工具加载该 ID，再动手；不要凭记忆改代码。

| 症状 / 任务 | skill ID |
|---|---|
| 生成或分析任何 HLS 代码前（pragma 作用域规则） | `hls-pragma-scope` |
| 这段代码能不能综合 | `hls-synthesizable` |
| 循环能否 pipeline，II / rewind / style 怎么配 | `hls-pipeline` |
| II 违例，要根因与证据（不改源码） | `hls-ii-diagnose` |
| 从吞吐目标反推 target_ti 与 pragma 布局 | `hls-perf-pragma` |
| 数组接口改流（ap_fifo / axis）风格检查 | `hls-array-to-stream` |
| m_axi burst 推断能不能用 | `hls-burst-inference` |
| stencil / array_stencil / 窗口优化适用性 | `hls-stencil-pattern` |
| line/window buffer 缺 drain（TOTAL_ITER）与验证 | `hls-line-buffer` |
| 多流 pipeline 拆成 dataflow 里的子流水链 | `hls-pipe-decomp` |
| 是否构成规范 dataflow 区（PIPO / hls::task） | `hls-dataflow` |
| 循环嵌套能否 flatten | `hls-flattenable` |
| 组件基本信息（源文件 / testbench / include / top） | `hls-component-basic-info` |
| 读综合报告 + pragma 报告 + 过滤后的综合 log | `hls-synth-report` |
| 读 cosim 报告 | `hls-cosim-report` |
| 读实现后时钟 / 资源 / Fail-Fast 利用率 | `hls-impl-report` |
| 读 dataflow 进程与通道信息 | `hls-dataflow-infos` |
| 跑 csim / csynth / cosim / impl 全流程 | `hls-run-flow` |
| 按指标（延迟 / DSP / 吞吐）迭代优化 kernel | `hls-optimize` |
| 把代码改成多级 dataflow 架构 | `hls-architect` |
| MATLAB 采样式代码转帧式 C++ | `hls-matlab-to-cpp` |
| RTL 仿真 / testbench / 覆盖率 / 回归 | `vivado-simulate-rtl` |
| 综合前 RTL lint | `vivado-rtl-lint` |
| elaboration 报错与关键警告 → RTL 修法 | `vivado-rtl-elaboration-analysis` |
| 时序违例 / UG906 方法学检查 | `vivado-timing-methodology-checks` |
| 用自然语言配 IP（AXI / Zynq PS / DMA / interconnect） | `vivado-ip-configurator` |
| 工程版本管理策略 / 生成构建脚本 | `vivado-revision-control` |
| 板上 ILA：触发 / arm / 捕获 / 导出 CSV·VCD | `hw-ila-debug` |
| 板上 VIO：读输入探针 / 驱动输出探针 | `hw-vio-debug` |
| 嵌入式平台 / 应用 / 可启动镜像 | `vitis-embedded` |

表里没有的症状：先 `vivado_doc_search` 查清机制，再决定是否需要技能。

## 2020.2 落差 → 降级策略

- `vivado-timing-methodology-checks`、`vivado-ip-configurator`、`hw-ila-debug`、`hw-vio-debug` 声明 **2026.1+**。在 2020.2 上新版 JSON 选项被拒时，退回原生文本报告（`report_methodology`、`report_timing_summary` 等），不要卡死或反复重试同一调用。
- HLS 工作流默认 Vitis Unified IDE（`v++` / `vitis-run`）；2020.2 改用 `vitis_hls.bat -f run.tcl`，csynth 报告在 `sol1/syn/report/*_csynth.rpt`。
- `segcfg-*`（Versal 分段配置）与 `vai-*`（NPU / AIE）与本项目无关，**不要加载**。

## 纯文档查询

`opencode run --agent docsearch "<问题>"` —— 该 agent 只保留 doc-search 工具，不做代码改动。

## 冲突优先级

本文件的铁律 > 技能正文里的通用建议 > 模型记忆。技能正文与本机 2020.2 / xc7z020 事实冲突时，以本文件为准，并在回复里说明降级原因。