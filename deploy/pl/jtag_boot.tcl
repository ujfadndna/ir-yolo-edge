# JTAG 全程引导（绕过工厂 FSBL）：自家 ps7_init 初始化 PS → 烧位流 → 下载内核/DTB → 跳转
# 用法: xsct -nodisp deploy/pl/jtag_boot.tcl
if {[catch {connect -url tcp:127.0.0.1:3121} err]} { puts "CONNECT_FAILED: $err"; exit 1 }
targets -set -nocase -filter {name =~ "*APU*"}
rst -system
after 800
catch { stop }
after 200
source {D:/Yolo-Redlight/build/xsa/ps7_init.tcl}
ps7_init
ps7_post_config
mwr -force 0xF8000008 0xDF0D
mwr -force 0xF8000178 [expr {[lindex [mrd -value -force 0xF8000178 1] 0] & 0xFFFFFFFE}]
mwr -force 0xF8000170 0x00200A00
mwr -force 0xF8000178 [expr {[lindex [mrd -value -force 0xF8000178 1] 0] | 0x1}]
puts [format "FCLK0_RB 0x%08X LVL_RB 0x%08X RST_RB 0x%08X" \
    [lindex [mrd -value -force 0xF8000170 1] 0] \
    [lindex [mrd -value -force 0xF8000900 1] 0] \
    [lindex [mrd -value -force 0xF8000240 1] 0]]
fpga -file {D:/Yolo-Redlight/build/dma-loopback-vivado/dma_loopback.runs/impl_1/dmaloop_wrapper.bit}
puts "FPGA_LOADED"
dow -data {D:/tftp_root/zImage} 0x08000000
puts "ZIMAGE_LOADED"
dow -data {D:/Yolo-Redlight/build/ir-pl-jtag.dtb} 0x0F000000
puts "DTB_LOADED"
targets -set -nocase -filter {name =~ "*Cortex-A9 MPCore #0"}
rwr r0 0x00000000
rwr r1 0xffffffff
rwr r2 0x0F000000
rwr pc 0x08000000
con
puts "KERNEL_STARTED"
exit
