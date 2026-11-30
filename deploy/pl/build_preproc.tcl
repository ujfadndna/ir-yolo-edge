# FPGA 预处理位流（S2b）：在回环结构（build_dma_loopback.tcl）的 DMA 与自定义模块 y14_preproc 之间插入预处理。
# 结构:
#   PS7(M_AXI_GP0 + S_AXI_HP0 + FCLK0 + fabric IRQ) → axi_interconnect → { axi_dma.S_AXI_LITE @0x40400000,
#       gpio_ctrl(双通道输出) @0x40410000, gpio_st(输入) @0x40420000 }
#   axi_dma.M_AXIS_MM2S(16bit) → y14_preproc → axi_dma.S_AXIS_S2MM(32bit)；两路 M_AXI 经 axi_interconnect → PS7.S_AXI_HP0
#   axi_dma.{mm2s,s2mm}_introut → xlconcat → ps7.IRQ_F2P（网表端口名 pl_ps_irq0，GIC 61）
#   gpio_ctrl 通道 1 → y14_preproc.ctrl_lo_gain；通道 2 的 bit0 经 xlslice → y14_preproc.frame_rst
#   y14_preproc.status_min_max → gpio_st（与回环位流不同：status 不再回环 ctrl，而是整帧统计）
# 用法（任意目录）: vivado -mode batch -source <本文件> -nolog -nojournal
# 产物: build/preproc-vivado/preproc.runs/impl_1/preproc_wrapper.bit
set root [file normalize [file join [file dirname [file normalize [info script]]] ../..]]
cd $root
file mkdir build/preproc-vivado
create_project -force preproc build/preproc-vivado -part xc7z020clg400-2
create_bd_design "preproc"
create_bd_cell -type ip -vlnv xilinx.com:ip:processing_system7 ps7
# PS7 只配端口：运行中的 PS 已由工厂 FSBL 配好，这里决定的是 PL 侧能用到哪些口
# DDR 预设按板载 2 片 16 位 4Gb（NT5CC256M16）设为 1 GB：它只决定地址表与 HP0 段，PS 本身仍由 FSBL 配置
set_property -dict [list \
    CONFIG.PCW_USE_M_AXI_GP0 {1} \
    CONFIG.PCW_USE_S_AXI_HP0 {1} \
    CONFIG.PCW_EN_CLK0_PORT {1} \
    CONFIG.PCW_USE_FABRIC_INTERRUPT {1} \
    CONFIG.PCW_IRQ_F2P_INTR {1} \
    CONFIG.PCW_FPGA0_PERIPHERAL_FREQMHZ {100} \
    CONFIG.PCW_UIPARAM_DDR_PARTNO {MT41K256M16 RE-125} \
] [get_bd_cells ps7]
# 自定义模块以 module-reference 单元接入：先把 RTL 读进工程，再按模块名引用
add_files -norecurse deploy/pl/rtl/y14_preproc.v
update_compile_order -fileset sources_1
create_bd_cell -type module -reference y14_preproc preproc
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_dma axi_dma
set_property -dict [list \
    CONFIG.c_include_sg {0} \
    CONFIG.c_sg_length_width {26} \
    CONFIG.c_include_mm2s {1} \
    CONFIG.c_include_s2mm {1} \
    CONFIG.c_m_axis_mm2s_tdata_width {16} \
    CONFIG.c_s_axis_s2mm_tdata_width {32} \
    CONFIG.c_m_axi_mm2s_data_width {64} \
    CONFIG.c_m_axi_s2mm_data_width {64} \
] [get_bd_cells axi_dma]
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_gpio gpio_ctrl
set_property -dict [list CONFIG.C_IS_DUAL {1} CONFIG.C_ALL_OUTPUTS {1} CONFIG.C_ALL_OUTPUTS_2 {1} \
    CONFIG.C_GPIO_WIDTH {32} CONFIG.C_GPIO2_WIDTH {32}] [get_bd_cells gpio_ctrl]
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_gpio gpio_st
set_property -dict [list CONFIG.C_IS_DUAL {0} CONFIG.C_GPIO_WIDTH {32} CONFIG.C_ALL_INPUTS {1}] [get_bd_cells gpio_st]
create_bd_cell -type ip -vlnv xilinx.com:ip:xlslice slice_rst
set_property -dict [list CONFIG.DIN_WIDTH {32} CONFIG.DIN_FROM {0} CONFIG.DIN_TO {0} CONFIG.DOUT_WIDTH {1}] [get_bd_cells slice_rst]
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect axi_ic
set_property -dict [list CONFIG.NUM_SI {1} CONFIG.NUM_MI {3}] [get_bd_cells axi_ic]
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect axi_hp
set_property -dict [list CONFIG.NUM_SI {2} CONFIG.NUM_MI {1}] [get_bd_cells axi_hp]
create_bd_cell -type ip -vlnv xilinx.com:ip:xlconcat xlconcat_irq
set_property -dict [list CONFIG.NUM_PORTS {2}] [get_bd_cells xlconcat_irq]

# 控制面：GP0 → 寄存器口
connect_bd_intf_net [get_bd_intf_pins ps7/M_AXI_GP0] [get_bd_intf_pins axi_ic/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_ic/M00_AXI] [get_bd_intf_pins axi_dma/S_AXI_LITE]
connect_bd_intf_net [get_bd_intf_pins axi_ic/M01_AXI] [get_bd_intf_pins gpio_ctrl/S_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_ic/M02_AXI] [get_bd_intf_pins gpio_st/S_AXI]
# 数据面：MM2S(16bit) → 预处理 → S2MM(32bit)，按引脚连线（不依赖接口推断）；MM2S 的 TLAST 不接，IP 靠计数判帧
connect_bd_net [get_bd_pins axi_dma/m_axis_mm2s_tdata]  [get_bd_pins preproc/s_axis_tdata]
connect_bd_net [get_bd_pins axi_dma/m_axis_mm2s_tvalid] [get_bd_pins preproc/s_axis_tvalid]
connect_bd_net [get_bd_pins preproc/s_axis_tready]       [get_bd_pins axi_dma/m_axis_mm2s_tready]
connect_bd_net [get_bd_pins preproc/m_axis_tdata]        [get_bd_pins axi_dma/s_axis_s2mm_tdata]
connect_bd_net [get_bd_pins preproc/m_axis_tvalid]       [get_bd_pins axi_dma/s_axis_s2mm_tvalid]
connect_bd_net [get_bd_pins axi_dma/s_axis_s2mm_tready]  [get_bd_pins preproc/m_axis_tready]
connect_bd_net [get_bd_pins preproc/m_axis_tlast]        [get_bd_pins axi_dma/s_axis_s2mm_tlast]
connect_bd_intf_net [get_bd_intf_pins axi_dma/M_AXI_MM2S] [get_bd_intf_pins axi_hp/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_dma/M_AXI_S2MM] [get_bd_intf_pins axi_hp/S01_AXI]
connect_bd_intf_net [get_bd_intf_pins axi_hp/M00_AXI] [get_bd_intf_pins ps7/S_AXI_HP0]
# 中断：DMA 两路 → concat → IRQ_F2P
connect_bd_net [get_bd_pins axi_dma/mm2s_introut] [get_bd_pins xlconcat_irq/In0]
connect_bd_net [get_bd_pins axi_dma/s2mm_introut] [get_bd_pins xlconcat_irq/In1]
connect_bd_net [get_bd_pins xlconcat_irq/dout] [get_bd_pins ps7/IRQ_F2P]
# 控制与状态：通道 1 = {gain, lo}；通道 2 bit0 = 帧复位；status = {max, min}
connect_bd_net [get_bd_pins gpio_ctrl/gpio_io_o]   [get_bd_pins preproc/ctrl_lo_gain]
connect_bd_net [get_bd_pins gpio_ctrl/gpio2_io_o] [get_bd_pins slice_rst/Din]
connect_bd_net [get_bd_pins slice_rst/Dout]        [get_bd_pins preproc/frame_rst]
connect_bd_net [get_bd_pins preproc/status_min_max] [get_bd_pins gpio_st/gpio_io_i]

foreach clk {ps7/M_AXI_GP0_ACLK ps7/S_AXI_HP0_ACLK axi_dma/s_axi_lite_aclk axi_dma/m_axi_mm2s_aclk \
             axi_dma/m_axi_s2mm_aclk axi_ic/ACLK axi_ic/S00_ACLK axi_ic/M00_ACLK axi_ic/M01_ACLK axi_ic/M02_ACLK \
             axi_hp/ACLK axi_hp/S00_ACLK axi_hp/S01_ACLK axi_hp/M00_ACLK \
             gpio_ctrl/s_axi_aclk gpio_st/s_axi_aclk preproc/aclk} {
    connect_bd_net [get_bd_pins ps7/FCLK_CLK0] [get_bd_pins $clk]
}
foreach rst {axi_dma/axi_resetn axi_ic/ARESETN axi_ic/S00_ARESETN axi_ic/M00_ARESETN axi_ic/M01_ARESETN \
             axi_ic/M02_ARESETN axi_hp/ARESETN axi_hp/S00_ARESETN axi_hp/S01_ARESETN axi_hp/M00_ARESETN \
             gpio_ctrl/s_axi_aresetn gpio_st/s_axi_aresetn preproc/aresetn} {
    connect_bd_net [get_bd_pins ps7/FCLK_RESET0_N] [get_bd_pins $rst]
}

# 地址表与 deploy/zynq/ir-yolo-edge-pl.dts 一致；HP0 覆盖整片 DDR
assign_bd_address -target_address_space /ps7/Data [get_bd_addr_segs axi_dma/S_AXI_LITE/Reg] -offset 0x40400000 -range 64K
assign_bd_address -target_address_space /ps7/Data [get_bd_addr_segs gpio_ctrl/S_AXI/Reg] -offset 0x40410000 -range 4K
assign_bd_address -target_address_space /ps7/Data [get_bd_addr_segs gpio_st/S_AXI/Reg] -offset 0x40420000 -range 4K
# HP0 的 DDR 地址段必须映射进 DMA 两个主口的地址空间（段名是 /ps7/S_AXI_HP0/HP0_DDR_LOWOCM；
# 不映射时 Vivado 报 BD 41-1356，主口地址表里没有 DDR）
foreach spc {/axi_dma/Data_MM2S /axi_dma/Data_S2MM} {
    assign_bd_address -target_address_space $spc [get_bd_addr_segs /ps7/S_AXI_HP0/HP0_DDR_LOWOCM]
}
# 门禁：HP0 段必须覆盖整片 DDR。互连交叉开关按这段的范围译码，范围外的访问到不了 PS 就被判 DECERR。
# PS7 默认 DDR 预设只有 512 MB（段 0x00000000–0x1FFFFFFF），保留内存 0x3F000000 落在外面
# （2026-11-26 板上实测 MM2S SR=0x5041）
set hp_rng [get_property RANGE [get_bd_addr_segs /ps7/S_AXI_HP0/HP0_DDR_LOWOCM]]
puts "HP0_SEG_RANGE $hp_rng"
if {$hp_rng < 0x40000000} { puts "HP0_SEG_TOO_SMALL"; exit 1 }

validate_bd_design
regenerate_bd_layout
make_wrapper -files [get_files preproc.bd] -top
add_files -norecurse [file normalize build/preproc-vivado/preproc.gen/sources_1/bd/preproc/hdl/preproc_wrapper.v]
set_property top preproc_wrapper [current_fileset]
generate_target all [get_files preproc.bd]
export_ip_user_files -of_objects [get_files preproc.bd] -no_script -sync -force -quiet
launch_runs synth_1 -jobs 4
wait_on_run synth_1
if {[get_property PROGRESS [get_runs synth_1]] ne "100%"} { puts "SYNTH_FAIL"; exit 1 }
launch_runs impl_1 -to_step write_bitstream -jobs 4
wait_on_run impl_1
if {[get_property PROGRESS [get_runs impl_1]] ne "100%"} { puts "IMPL_FAIL"; exit 1 }
# 时序门：实现跑完不等于能用。最差建立裕量为负的位流在板上会出错，直接判失败
set wns [get_property STATS.WNS [get_runs impl_1]]
puts "TIMING_WNS $wns"
if {$wns < 0} { puts "TIMING_FAIL"; exit 1 }
set bit [file normalize build/preproc-vivado/preproc.runs/impl_1/preproc_wrapper.bit]
if {[file exists $bit]} { puts "BITSTREAM_OK $bit" } else { puts "BITSTREAM_FAIL"; exit 1 }
exit
