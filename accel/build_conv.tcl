# conv1x1 权重流式卷积加速器位流（module-reference 接入 HLS RTL）。
# 结构: PS7(M_AXI_GP0 + S_AXI_HP0 + FCLK0) → axi_ic → conv1x1.s_axi_ctrl @0x43C00000
#       conv1x1.m_axi_gmem0/1/2 → axi_hp → PS7.S_AXI_HP0（整片 DDR）
# 用法: vivado -mode batch -source build_conv.tcl -nolog -nojournal
set root D:/Yolo_Red
cd $root
# RTL 守卫放在建工程之前：磁盘上的 syn/verilog 可能比位流新（曾出现 v9 DATAFLOW RTL 覆盖 v8，
# 而本脚本直接 glob 它就悄悄装上更慢的 v9）。失败要早退，别先 -force 覆盖掉已有位流证据。
proc rtl_sig {dir} {
    set parts {}
    foreach f [lsort [glob -nocomplain -directory $dir *.v]] {
        lappend parts "[file tail $f]:[file size $f]"
    }
    return [join $parts ","]
}
set rtl_dir $root/build/hls_conv/hls_conv_prj/sol1/syn/verilog
set stamp $root/build/hls_conv/SOLUTION_STAMP
if {![file exists $stamp]} {
    puts "STALE_RTL_NO_STAMP: 先跑 vitis_hls -f accel/run_hls.tcl 生成 SOLUTION_STAMP"; exit 1
}
array set st {}
set fh [open $stamp r]
foreach line [split [read $fh] "\n"] {
    if {[regexp {^(\S+)\s+(.*)$} [string trim $line] -> k v]} { set st($k) $v }
}
close $fh
foreach f [glob -nocomplain -directory $rtl_dir *.v] {
    if {[regexp {_compute\.v$|_read_in|_write_out|_fifo_} [file tail $f]]} {
        puts "DATAFLOW_RTL_REJECTED: [file tail $f]（v9 乒乓实测 8.78ms 慢于 v8 3.08ms，已弃用）"; exit 1
    }
}
if {![info exists st(RTL_SIG)] || [rtl_sig $rtl_dir] ne $st(RTL_SIG)} {
    puts "RTL_CHANGED_AFTER_SYNTH: syn/verilog 与 SOLUTION_STAMP 不符，重跑 HLS"; exit 1
}
if {[file size $root/accel/conv1x1.cpp] != $st(SRC_SIZE)} {
    puts "SOURCE_CHANGED_RERUN_HLS: accel/conv1x1.cpp 与综合时的源码不一致"; exit 1
}
set rpt $root/build/hls_conv/hls_conv_prj/sol1/syn/report/conv1x1_csynth.rpt
set fh [open $rpt r]; set txt [read $fh]; close $fh
set datestr "?"
regexp {\* Date:[ \t]*([^\r\n]+)} $txt -> datestr
if {$datestr ne $st(CSYNTH_DATE)} {
    puts "REPORT_MISMATCH: csynth.rpt($datestr) 与 stamp($st(CSYNTH_DATE)) 不符"; exit 1
}
puts "RTL_GUARD_OK src=$st(SRC_SIZE) date=$datestr"
file mkdir build/conv-vivado
create_project -force conv_accel build/conv-vivado -part xc7z020clg400-2
create_bd_design "conv_top"
create_bd_cell -type ip -vlnv xilinx.com:ip:processing_system7 ps7
set_property -dict [list \
    CONFIG.PCW_USE_M_AXI_GP0 {1} \
    CONFIG.PCW_USE_S_AXI_HP0 {1} \
    CONFIG.PCW_EN_CLK0_PORT {1} \
    CONFIG.PCW_FPGA0_PERIPHERAL_FREQMHZ {100} \
    CONFIG.PCW_UIPARAM_DDR_PARTNO {MT41K256M16 RE-125} \
] [get_bd_cells ps7]
# HLS RTL 以 module-reference 接入
add_files -norecurse [glob build/hls_conv/hls_conv_prj/sol1/syn/verilog/*.v]
update_compile_order -fileset sources_1
create_bd_cell -type module -reference conv1x1 conv0
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect axi_ic
set_property -dict [list CONFIG.NUM_SI {1} CONFIG.NUM_MI {1}] [get_bd_cells axi_ic]
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect axi_hp
set_property -dict [list CONFIG.NUM_SI {3} CONFIG.NUM_MI {1}] [get_bd_cells axi_hp]
# 控制面 GP0 → conv ctrl
connect_bd_intf_net [get_bd_intf_pins ps7/M_AXI_GP0] [get_bd_intf_pins axi_ic/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_ic/M00_AXI] [get_bd_intf_pins conv0/s_axi_ctrl]
# 数据面 gmem0/1/2 → HP0
connect_bd_intf_net [get_bd_intf_pins conv0/m_axi_gmem0] [get_bd_intf_pins axi_hp/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins conv0/m_axi_gmem1] [get_bd_intf_pins axi_hp/S01_AXI]
connect_bd_intf_net [get_bd_intf_pins conv0/m_axi_gmem2] [get_bd_intf_pins axi_hp/S02_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_hp/M00_AXI] [get_bd_intf_pins ps7/S_AXI_HP0]
foreach clk {ps7/M_AXI_GP0_ACLK ps7/S_AXI_HP0_ACLK conv0/ap_clk axi_ic/ACLK axi_ic/S00_ACLK axi_ic/M00_ACLK \
             axi_hp/ACLK axi_hp/S00_ACLK axi_hp/S01_ACLK axi_hp/S02_ACLK axi_hp/M00_ACLK} {
    connect_bd_net [get_bd_pins ps7/FCLK_CLK0] [get_bd_pins $clk]
}
foreach rst {conv0/ap_rst_n axi_ic/ARESETN axi_ic/S00_ARESETN axi_ic/M00_ARESETN \
             axi_hp/ARESETN axi_hp/S00_ARESETN axi_hp/S01_ARESETN axi_hp/S02_ARESETN axi_hp/M00_ARESETN} {
    connect_bd_net [get_bd_pins ps7/FCLK_RESET0_N] [get_bd_pins $rst]
}
assign_bd_address -target_address_space /ps7/Data [get_bd_addr_segs conv0/s_axi_ctrl/reg0] -offset 0x43C00000 -range 64K
foreach spc {/conv0/m_axi_gmem0 /conv0/m_axi_gmem1 /conv0/m_axi_gmem2} {
    assign_bd_address -target_address_space $spc [get_bd_addr_segs /ps7/S_AXI_HP0/HP0_DDR_LOWOCM]
}
set hp_rng [get_property RANGE [get_bd_addr_segs /ps7/S_AXI_HP0/HP0_DDR_LOWOCM]]
puts "HP0_SEG_RANGE $hp_rng"
if {$hp_rng < 0x40000000} { puts "HP0_SEG_TOO_SMALL"; exit 1 }
validate_bd_design
regenerate_bd_layout
make_wrapper -files [get_files conv_top.bd] -top
add_files -norecurse [file normalize build/conv-vivado/conv_accel.gen/sources_1/bd/conv_top/hdl/conv_top_wrapper.v]
set_property top conv_top_wrapper [current_fileset]
generate_target all [get_files conv_top.bd]
export_ip_user_files -of_objects [get_files conv_top.bd] -no_script -sync -force -quiet
launch_runs synth_1 -jobs 4
wait_on_run synth_1
if {[get_property PROGRESS [get_runs synth_1]] ne "100%"} { puts "SYNTH_FAIL"; exit 1 }
launch_runs impl_1 -to_step write_bitstream -jobs 4
wait_on_run impl_1
if {[get_property PROGRESS [get_runs impl_1]] ne "100%"} { puts "IMPL_FAIL"; exit 1 }
set wns [get_property STATS.WNS [get_runs impl_1]]
puts "TIMING_WNS $wns"
if {$wns < 0} { puts "TIMING_FAIL"; exit 1 }
set bit [file normalize build/conv-vivado/conv_accel.runs/impl_1/conv_top_wrapper.bit]
if {[file exists $bit]} { puts "BITSTREAM_OK $bit" } else { puts "BITSTREAM_FAIL"; exit 1 }
exit