# 探针位流：bw_probe 独占 HP0/HP1（对照 PoC 三口挤一个 HP0 的 124MB/s），mac64 走 HP2。
# 一次构建同时回答两个问题：HP 持续带宽是多少、64 路 MAC 在 100MHz/-2 上时序裕量多少。
# 用法: vivado -mode batch -source deploy/pl/build_probe.tcl -nolog -nojournal
set root D:/Yolo_Red
cd $root
file mkdir build/probe-vivado
create_project -force probe_accel build/probe-vivado -part xc7z020clg400-2
create_bd_design "probe_top"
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
add_files -norecurse [glob build/hls_probe/hls_probe_prj/sol_bw/syn/verilog/*.v]
add_files -norecurse [glob build/hls_probe/hls_probe_prj/sol_mac/syn/verilog/*.v]
update_compile_order -fileset sources_1
create_bd_cell -type module -reference bw_probe bw0
create_bd_cell -type module -reference mac64 mac0
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect axi_ic
set_property -dict [list CONFIG.NUM_SI {1} CONFIG.NUM_MI {2}] [get_bd_cells axi_ic]
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect axi_hp
set_property -dict [list CONFIG.NUM_SI {3} CONFIG.NUM_MI {1}] [get_bd_cells axi_hp]
# HLS m_axi 是 AXI4，PS7 HP 口是 AXI3，不能直连（BD 41-1285），必须经互联做协议转换。
# 每个 HP 口配独立 1→1 互联，避免 arbitration 混入带宽对照。
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect axi_hp0
set_property -dict [list CONFIG.NUM_SI {1} CONFIG.NUM_MI {1}] [get_bd_cells axi_hp0]
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect axi_hp1
set_property -dict [list CONFIG.NUM_SI {1} CONFIG.NUM_MI {1}] [get_bd_cells axi_hp1]
connect_bd_intf_net [get_bd_intf_pins ps7/M_AXI_GP0] [get_bd_intf_pins axi_ic/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_ic/M00_AXI] [get_bd_intf_pins bw0/s_axi_ctrl]
connect_bd_intf_net [get_bd_intf_pins axi_ic/M01_AXI] [get_bd_intf_pins mac0/s_axi_ctrl]
connect_bd_intf_net [get_bd_intf_pins bw0/m_axi_gmem0] [get_bd_intf_pins axi_hp0/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_hp0/M00_AXI] [get_bd_intf_pins ps7/S_AXI_HP0]
connect_bd_intf_net [get_bd_intf_pins bw0/m_axi_gmem1] [get_bd_intf_pins axi_hp1/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_hp1/M00_AXI] [get_bd_intf_pins ps7/S_AXI_HP1]
connect_bd_intf_net [get_bd_intf_pins mac0/m_axi_gmem0] [get_bd_intf_pins axi_hp/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins mac0/m_axi_gmem1] [get_bd_intf_pins axi_hp/S01_AXI]
connect_bd_intf_net [get_bd_intf_pins mac0/m_axi_gmem2] [get_bd_intf_pins axi_hp/S02_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_hp/M00_AXI] [get_bd_intf_pins ps7/S_AXI_HP2]
foreach clk {ps7/M_AXI_GP0_ACLK ps7/S_AXI_HP0_ACLK ps7/S_AXI_HP1_ACLK ps7/S_AXI_HP2_ACLK \
             bw0/ap_clk mac0/ap_clk axi_ic/ACLK axi_ic/S00_ACLK axi_ic/M00_ACLK axi_ic/M01_ACLK \
             axi_hp/ACLK axi_hp/S00_ACLK axi_hp/S01_ACLK axi_hp/S02_ACLK axi_hp/M00_ACLK \
             axi_hp0/ACLK axi_hp0/S00_ACLK axi_hp0/M00_ACLK axi_hp1/ACLK axi_hp1/S00_ACLK axi_hp1/M00_ACLK} {
    connect_bd_net [get_bd_pins ps7/FCLK_CLK0] [get_bd_pins $clk]
}
foreach rst {bw0/ap_rst_n mac0/ap_rst_n axi_ic/ARESETN axi_ic/S00_ARESETN axi_ic/M00_ARESETN axi_ic/M01_ARESETN \
             axi_hp/ARESETN axi_hp/S00_ARESETN axi_hp/S01_ARESETN axi_hp/S02_ARESETN axi_hp/M00_ARESETN \
             axi_hp0/ARESETN axi_hp0/S00_ARESETN axi_hp0/M00_ARESETN axi_hp1/ARESETN axi_hp1/S00_ARESETN axi_hp1/M00_ARESETN} {
    connect_bd_net [get_bd_pins ps7/FCLK_RESET0_N] [get_bd_pins $rst]
}
assign_bd_address -target_address_space /ps7/Data [get_bd_addr_segs bw0/s_axi_ctrl/reg0] -offset 0x43C00000 -range 64K
assign_bd_address -target_address_space /ps7/Data [get_bd_addr_segs mac0/s_axi_ctrl/reg0] -offset 0x43C10000 -range 64K
# 每个 master 必须赋它实际连到的那个 HP 口的段（跨口赋值会报 BD 5-126）
assign_bd_address -target_address_space /bw0/m_axi_gmem0 [get_bd_addr_segs /ps7/S_AXI_HP0/HP0_DDR_LOWOCM]
assign_bd_address -target_address_space /bw0/m_axi_gmem1 [get_bd_addr_segs /ps7/S_AXI_HP1/HP1_DDR_LOWOCM]
foreach spc {/mac0/m_axi_gmem0 /mac0/m_axi_gmem1 /mac0/m_axi_gmem2} {
    assign_bd_address -target_address_space $spc [get_bd_addr_segs /ps7/S_AXI_HP2/HP2_DDR_LOWOCM]
}
validate_bd_design
regenerate_bd_layout
make_wrapper -files [get_files probe_top.bd] -top
add_files -norecurse [file normalize build/probe-vivado/probe_accel.gen/sources_1/bd/probe_top/hdl/probe_top_wrapper.v]
set_property top probe_top_wrapper [current_fileset]
generate_target all [get_files probe_top.bd]
export_ip_user_files -of_objects [get_files probe_top.bd] -no_script -sync -force -quiet
launch_runs synth_1 -jobs 4
wait_on_run synth_1
if {[get_property PROGRESS [get_runs synth_1]] ne "100%"} { puts "SYNTH_FAIL"; exit 1 }
launch_runs impl_1 -to_step write_bitstream -jobs 4
wait_on_run impl_1
if {[get_property PROGRESS [get_runs impl_1]] ne "100%"} { puts "IMPL_FAIL"; exit 1 }
set wns [get_property STATS.WNS [get_runs impl_1]]
puts "TIMING_WNS $wns"
if {$wns < 0} { puts "TIMING_FAIL"; exit 1 }
set bit [file normalize build/probe-vivado/probe_accel.runs/impl_1/probe_top_wrapper.bit]
if {[file exists $bit]} { puts "BITSTREAM_OK $bit" } else { puts "BITSTREAM_FAIL"; exit 1 }
exit