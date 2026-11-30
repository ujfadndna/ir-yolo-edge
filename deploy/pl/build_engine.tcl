# 全量卷积引擎位流。三个 gmem 各走独立 HP 口 + 独立 1→1 互联：
# 探针实测分离口持续带宽 359MB/s，而 PoC 三口挤一个 3→1 互联进单 HP0 只有 124MB/s。
# HLS m_axi 是 AXI4、PS7 HP 是 AXI3，必须经互联转换（直连报 BD 41-1285）。
# 用法: vivado -mode batch -source deploy/pl/build_engine.tcl -nolog -nojournal
set root D:/Yolo_Red
cd $root
set rtl $root/build/hls_engine/hls_engine_prj/sol1/syn/verilog
if {![file exists $rtl/conv_engine.v]} { puts "RTL_MISSING: 先跑 vitis_hls -f accel/run_engine.tcl"; exit 1 }
file mkdir build/engine-vivado
create_project -force engine_accel build/engine-vivado -part xc7z020clg400-2
create_bd_design "engine_top"
create_bd_cell -type ip -vlnv xilinx.com:ip:processing_system7 ps7
set_property -dict [list \
    CONFIG.PCW_USE_M_AXI_GP0 {1} \
    CONFIG.PCW_USE_S_AXI_HP0 {1} \
    CONFIG.PCW_USE_S_AXI_HP1 {1} \
    CONFIG.PCW_USE_S_AXI_HP2 {1} \
    CONFIG.PCW_EN_CLK0_PORT {1} \
    CONFIG.PCW_FPGA0_PERIPHERAL_FREQMHZ {100} \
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
launch_runs synth_1 -jobs 4
wait_on_run synth_1
if {[get_property PROGRESS [get_runs synth_1]] ne "100%"} { puts "SYNTH_FAIL"; exit 1 }
launch_runs impl_1 -to_step write_bitstream -jobs 4
wait_on_run impl_1
if {[get_property PROGRESS [get_runs impl_1]] ne "100%"} { puts "IMPL_FAIL"; exit 1 }
set wns [get_property STATS.WNS [get_runs impl_1]]
puts "TIMING_WNS $wns"
if {$wns < 0} { puts "TIMING_FAIL"; exit 1 }
set bit [file normalize build/engine-vivado/engine_accel.runs/impl_1/engine_top_wrapper.bit]
if {[file exists $bit]} { puts "BITSTREAM_OK $bit" } else { puts "BITSTREAM_FAIL"; exit 1 }
exit