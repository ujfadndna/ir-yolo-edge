# 全量卷积引擎位流。三个 gmem 各走独立 HP 口 + 独立 1→1 互联：
# 探针实测分离口持续带宽 359MB/s，而 PoC 三口挤一个 3→1 互联进单 HP0 只有 124MB/s。
# HLS m_axi 是 AXI4、PS7 HP 是 AXI3，必须经互联转换（直连报 BD 41-1285）。
# 用法: vivado -mode batch -source deploy/pl/build_engine.tcl -nolog -nojournal
#       （批处理需 set ENGINE_BATCH=1，保留 exit 语义）
#       或 MCP 会话内: cd D:/Yolo_Red; source deploy/pl/build_engine.tcl（不退场，
#       结果写 build/engine_build_status.txt，WNS/位流路径见 VERDICT 行）
# 退出/落盘二合一：批处理 exit 带码；会话模式打印并写状态文件。
# 注意：MCP 模式 batch_exit 必须终止脚本流程（return -code return 向 source 传播），
# 否则 TIMING_FAIL 分支会继续落到 BITSTREAM_OK 分支二次覆写 VERDICT（2026-12-01 已踩）。
proc batch_exit {code wns} {
    set fh [open build/engine_build_status.txt w]
    puts $fh "VERDICT code=$code WNS=$wns"
    close $fh
    puts "BUILD_DONE_CODE $code WNS $wns"
    if {[info exists ::env(ENGINE_BATCH)]} { exit $code }
    return -code return
}
set root D:/Yolo_Red
cd $root
# M2b（12-02）：时钟与 impl 策略可由环境变量覆盖（FCLK_MHZ=100/111/143，IMPL_STRATEGY=Congestion_SpreadLogic_high/Performance_ExplorePostRoutePhysOpt…）
set fclk_mhz [expr {[info exists ::env(FCLK_MHZ)] ? $env(FCLK_MHZ) : 100}]
set impl_strategy [expr {[info exists ::env(IMPL_STRATEGY)] ? $env(IMPL_STRATEGY) : "Congestion_SpreadLogic_high"}]
puts "BUILD_KNOBS FCLK=${fclk_mhz}MHz IMPL_STRATEGY=$impl_strategy"
# 12-02 布线耗时根因之一（AMD AR 71571 / AR 990620 / UG911）：Windows 上 place_design 与 route_design
# 默认多线程只开 2 核（"MT four cores in Linux or two cores in Windows"），E@125 日志实锤
# "Multithreading enabled ... maximum of 2 CPUs"、cpu/elapsed=1.7×，而本机 16 核。
# 必须在 launch_runs 之前设（run 脚本继承父会话参数）；验证门：impl runme.log 出现 "maximum of 8 CPUs"。
set max_threads [expr {[info exists ::env(MAX_THREADS)] ? $env(MAX_THREADS) : 8}]
set_param general.maxThreads $max_threads
puts "BUILD_KNOBS general.maxThreads=$max_threads"
set rtl $root/build/hls_engine/hls_engine_prj/sol1/syn/verilog
if {![file exists $rtl/conv_engine.v]} { puts "RTL_MISSING: 先跑 vitis_hls -f accel/run_engine.tcl"; batch_exit 1 na }
file mkdir build/engine-vivado
# 断点续跑：工程存在则复用（PS7/互联的 OOC 综合缓存不被 create_project -force 杀掉），
# 只重综合变更模块；否则全量创建
set proj build/engine-vivado/engine_accel.xpr
if {[catch {current_project} curproj] == 0} { close_project }  ;# 会话模式重入：先关掉上次留下的工程
if {[file exists $proj]} {
    open_project $proj
    # === RTL 同步（第 11 轮教训：module-reference 的 OOC 运行不受 reset_run synth_1
    # 级联复位；HLS 重新生成后文件名会变（mul_32s_32s_64_1_1 → _3_1、新增 pl_mul64），
    # 旧注册列表 + 未复位的 OOC dcp = 74 分钟 impl 综合的仍是老 RTL（2026-12-01 实锤）===
    foreach f [get_files -quiet -of_objects [get_filesets sources_1]] {
        if {[string first "hls_engine" $f] >= 0} {
            remove_files -fileset sources_1 $f
        }
    }
    add_files -norecurse [glob $rtl/*.v]
    update_compile_order -fileset sources_1
    # RTL 内部 FSM 状态数变了 → BD 生成的 wrapper 里的命名参数覆写失效
    # （ap_ST_fsm_stateN does not exist，实测 ERROR Synth 8-7136），
    # 必须 update_module_reference 重生成 wrapper；eng0 端口接口未变，连接不受影响。
    # 三个 2020.2 实锤（12-01 F2 重建踩过）：
    #  ① open_project 后 BD 不在内存，get_bd_cells 返回空 → 旧守卫 [llength [get_bd_cells eng0]]>0 恒假，刷新被整个跳过；
    #  ② 必须用 [get_ips engine_top_eng0_0] 形式：[get_bd_cells eng0] 形式抛空错误 {} 且不干活（加 -quiet 返回 0 也不干活）；
    #  ③ get_ips 形式干完活后把写出的 .xci 路径当命令求值，错误逃出 catch 中止整个脚本（source 上下文同样）；
    #     加 -quiet 则既刷新又不中止。-quiet 也会吞掉真实失败，故以 report_ip_status 的 eng0 行 Up-to-date 作判定，
    #     失败立即退场，不等 30 分钟综合才报 8-7136。
    open_bd_design [get_files engine_top.bd]
    # M2b：已有工程重入时 PS7 的 FCLK 配置也要按 FCLK_MHZ 更新（fresh-create 分支之外的唯一入口），
    # 变了就重置 ps7 的 OOC 综合（否则缓存的是旧时钟的 PS7）。
    set cur_fclk [get_property -quiet CONFIG.PCW_FPGA0_PERIPHERAL_FREQMHZ [get_bd_cells ps7]]
    if {$cur_fclk ne $fclk_mhz} {
        set_property -dict [list CONFIG.PCW_FPGA0_PERIPHERAL_FREQMHZ $fclk_mhz] [get_bd_cells ps7]
        if {[llength [get_runs -quiet engine_top_ps7_0_synth_1]] > 0} { reset_run engine_top_ps7_0_synth_1 }
        puts "PS7_FCLK_UPDATED $cur_fclk -> $fclk_mhz MHz (PS7 OOC reset)"
    }
    set umr_msg ""
    catch {update_module_reference -quiet [get_ips engine_top_eng0_0]} umr_msg
    set st [report_ip_status -return_string -quiet]
    set eng0_row ""
    foreach l [split $st "\n"] { if {[string match "*engine_top_eng0_0*" $l]} { set eng0_row $l } }
    if {![string match "*Up-to-date*" $eng0_row]} {
        puts "MODULE_REF_STALE: $eng0_row ($umr_msg)"; batch_exit 1 na
    }
    puts "MODULE_REF_UP_TO_DATE"
    # M2b：eng0 模块引用的 AXI 接口自带 FREQ_HZ（HLS 建口时写死 100 MHz；必须在 update_module_reference 之后设，刷新会把接口参数重推断回 100 MHz——12-02 实锤），PS7 改频后必须同步到 PS7 实际频率，
    # 否则 validate 报 BD 41-237 FREQ_HZ mismatch（auto_ds 111111115 vs eng0 100000000）。
    set fclk_hz [get_property CONFIG.FREQ_HZ [get_bd_pins /ps7/FCLK_CLK0]]
    foreach ifc {m_axi_gmem0 m_axi_gmem1 m_axi_gmem2 s_axi_ctrl} {
        set_property CONFIG.FREQ_HZ $fclk_hz [get_bd_intf_pins /eng0/$ifc]
    }
    save_bd_design
    puts "ENG0_FREQ_HZ_SYNCED $fclk_hz"
    generate_target all [get_files engine_top.bd]
    save_bd_design
    if {[llength [get_runs -quiet engine_top_eng0_0_synth_1]] > 0} {
        reset_run engine_top_eng0_0_synth_1
        puts "ENG0_OOC_RESET"
    }
} else {
create_project -force engine_accel build/engine-vivado -part xc7z020clg400-2
create_bd_design "engine_top"
create_bd_cell -type ip -vlnv xilinx.com:ip:processing_system7 ps7
set_property -dict [list \
    CONFIG.PCW_USE_M_AXI_GP0 {1} \
    CONFIG.PCW_USE_S_AXI_HP0 {1} \
    CONFIG.PCW_USE_S_AXI_HP1 {1} \
    CONFIG.PCW_USE_S_AXI_HP2 {1} \
    CONFIG.PCW_EN_CLK0_PORT {1} \
    CONFIG.PCW_FPGA0_PERIPHERAL_FREQMHZ $fclk_mhz \
    CONFIG.PCW_UIPARAM_DDR_PARTNO {MT41K256M16 RE-125} \
] [get_bd_cells ps7]
add_files -norecurse [glob $rtl/*.v]
update_compile_order -fileset sources_1
create_bd_cell -type module -reference conv_engine eng0
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect axi_ic
set_property -dict [list CONFIG.NUM_SI {1} CONFIG.NUM_MI {1}] [get_bd_cells axi_ic]
connect_bd_intf_net [get_bd_intf_pins ps7/M_AXI_GP0] [get_bd_intf_pins axi_ic/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_ic/M00_AXI] [get_bd_intf_pins eng0/s_axi_ctrl]
set hpmap {gmem0 HP0 gmem1 HP1 gmem2 HP2}
foreach {g hp} $hpmap {
    create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect ic_$g
    set_property -dict [list CONFIG.NUM_SI {1} CONFIG.NUM_MI {1}] [get_bd_cells ic_$g]
    connect_bd_intf_net [get_bd_intf_pins eng0/m_axi_$g] [get_bd_intf_pins ic_$g/S00_AXI]
    connect_bd_intf_net [get_bd_intf_pins ic_$g/M00_AXI] [get_bd_intf_pins ps7/S_AXI_$hp]
    connect_bd_net [get_bd_pins ps7/FCLK_CLK0] [get_bd_pins ic_$g/ACLK]
    connect_bd_net [get_bd_pins ps7/FCLK_CLK0] [get_bd_pins ic_$g/S00_ACLK]
    connect_bd_net [get_bd_pins ps7/FCLK_CLK0] [get_bd_pins ic_$g/M00_ACLK]
    connect_bd_net [get_bd_pins ps7/FCLK_RESET0_N] [get_bd_pins ic_$g/ARESETN]
    connect_bd_net [get_bd_pins ps7/FCLK_RESET0_N] [get_bd_pins ic_$g/S00_ARESETN]
    connect_bd_net [get_bd_pins ps7/FCLK_RESET0_N] [get_bd_pins ic_$g/M00_ARESETN]
    connect_bd_net [get_bd_pins ps7/FCLK_CLK0] [get_bd_pins ps7/S_AXI_${hp}_ACLK]
    assign_bd_address -target_address_space /eng0/m_axi_$g [get_bd_addr_segs /ps7/S_AXI_$hp/${hp}_DDR_LOWOCM]
}
foreach clk {ps7/M_AXI_GP0_ACLK eng0/ap_clk axi_ic/ACLK axi_ic/S00_ACLK axi_ic/M00_ACLK} {
    connect_bd_net [get_bd_pins ps7/FCLK_CLK0] [get_bd_pins $clk]
}
foreach rst {eng0/ap_rst_n axi_ic/ARESETN axi_ic/S00_ARESETN axi_ic/M00_ARESETN} {
    connect_bd_net [get_bd_pins ps7/FCLK_RESET0_N] [get_bd_pins $rst]
}
assign_bd_address -target_address_space /ps7/Data [get_bd_addr_segs eng0/s_axi_ctrl/reg0] -offset 0x43C00000 -range 64K
validate_bd_design
regenerate_bd_layout
make_wrapper -files [get_files engine_top.bd] -top
add_files -norecurse [file normalize build/engine-vivado/engine_accel.gen/sources_1/bd/engine_top/hdl/engine_top_wrapper.v]
set_property top engine_top_wrapper [current_fileset]
generate_target all [get_files engine_top.bd]
export_ip_user_files -of_objects [get_files engine_top.bd] -no_script -sync -force -quiet
}
# 拥塞收敛策略（AMD AR #66314 + WP480 §congestion）：94% DSP / 88% BRAM / 81% LUT 的密度
# 触发布线拥塞（第 9 轮 route 后 WNS -1.253，ab_reg CARRY4 链被拉长）。
# Flow_AlternateRoutability = 拥塞优化综合（含 -no_lc）；Congestion_SpreadLogic_high = AltSpreadLogic 布局散开
set_property STRATEGY Flow_AlternateRoutability [get_runs synth_1]
set_property STRATEGY $impl_strategy [get_runs impl_1]
set_property STEPS.PHYS_OPT_DESIGN.IS_ENABLED true [get_runs impl_1]
# 增量实现：以上一轮 routed.dcp 为引导（netlist 局部变化时省 ~50% impl 时间）。
# 注意：先拷到安全位置再引用——reset_run synth_1 级联重置 impl_1 时会删除其自身产物
# （含 routed.dcp 本体），直接引用会被 launch_runs 以"文件不存在"拒绝（已踩）。
# 陈旧属性二次坑：上一轮 set 的 INCREMENTAL_CHECKPOINT 存进 .xpr，若其文件后来也被
# 级联删除而本轮守卫未触发（file exists 为假），launch_runs 仍按陈旧属性拒绝（12:38 已踩）。
set routed_dcp build/engine-vivado/engine_accel.runs/impl_1/engine_top_wrapper_routed.dcp
set guidance build/engine-vivado/guidance_routed.dcp
if {[file exists $routed_dcp]} {
    file copy -force $routed_dcp $guidance
}
if {[file exists $guidance]} {
    set_property INCREMENTAL_CHECKPOINT $guidance [get_runs impl_1]
    puts "INCREMENTAL_GUIDANCE $guidance"
} else {
    # 引导不可用：必须清掉 run 上残留的陈旧属性，全量 impl
    set_property INCREMENTAL_CHECKPOINT "" [get_runs impl_1]
    puts "INCREMENTAL_GUIDANCE none (full impl)"
}
reset_run synth_1
launch_runs synth_1 -jobs 4
wait_on_run synth_1
if {[get_property PROGRESS [get_runs synth_1]] ne "100%"} { puts "SYNTH_FAIL"; batch_exit 1 na }
# 四道门②资源门（12-02，AMD RQS 阈值 + AR 66314：LUT>80% 极难布通、BRAM>80% 影响收敛）：
# 综合后用 Vivado 真数字判（HLS 估算把加法器算成 LUT，虚高 2.5×，不能当门）。过线才 launch impl，
# 否则在这里停下——E@125 就是在 LUT 80%/BRAM 99% 下启动了 4 小时不收敛的布线。可用 UTIL_LUT/UTIL_BRAM 放宽。
set util_lut_max [expr {[info exists ::env(UTIL_LUT)] ? $env(UTIL_LUT) : 40000}]
set util_bram_max [expr {[info exists ::env(UTIL_BRAM)] ? $env(UTIL_BRAM) : 80}]
open_run synth_1 -name synth_1
set u [report_utilization -return_string]
set g_lut -1; set g_bram -1; set g_dsp -1
foreach l [split $u "\n"] {
    if {[regexp {^\| Slice LUTs\*?\s*\|\s*([0-9]+)} $l -> v]} { set g_lut $v }
    if {[regexp {^\| Block RAM Tile\s*\|\s*([0-9]+)} $l -> v]} { set g_bram $v }
    if {[regexp {^\| DSPs\s*\|\s*([0-9]+)} $l -> v]} { set g_dsp $v }
}
puts "UTIL_GATE LUT=$g_lut BRAM_TILES=$g_bram DSP=$g_dsp (limits LUT<=$util_lut_max BRAM<=$util_bram_max)"
close_design
if {$g_lut > $util_lut_max || $g_bram > $util_bram_max} { puts "UTIL_GATE_FAIL"; batch_exit 1 na }
launch_runs impl_1 -to_step write_bitstream -jobs 4
wait_on_run impl_1
if {[get_property PROGRESS [get_runs impl_1]] ne "100%"} { puts "IMPL_FAIL"; batch_exit 1 na }
set wns [get_property STATS.WNS [get_runs impl_1]]
puts "TIMING_WNS $wns"
if {$wns < 0} { puts "TIMING_FAIL"; batch_exit 1 $wns }
set bit [file normalize build/engine-vivado/engine_accel.runs/impl_1/engine_top_wrapper.bit]
if {[file exists $bit]} { puts "BITSTREAM_OK $bit"; batch_exit 0 $wns } else { puts "BITSTREAM_FAIL"; batch_exit 1 $wns }