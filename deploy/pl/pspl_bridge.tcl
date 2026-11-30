# PS↔PL 桥使能（触碰 PL 之前必须执行；缺一即 AXI 挂死——2026-11-24 三次挂死实证）：
#   ① FCLK0 门控 0xF8000178 bit0 = 0（SET_TO_DISABLE 语义）
#   ② 电平移位器 LVL_SHFTR_EN 0xF8000900 = 0xF（UG585 附录 B：bits[3:0] 0x0A=PS→PL，0xF=全部方向；
#      bit4 标注「Reserved. Do not modify」——2026-11-26 实测写 0xFA（含 bit4）会整板挂死，规范值 0xF 稳定）
#   ③ FPGA_RST_CTRL 0xF8000240 = 0：清除 PL 相关软复位（UG585 配置序列要求；复位值 0x01F33F0F，
#      其中多个「Reserved - always write with 0」位上电为 1，AFI 寄存器章节要求 FPGA_AXDSN 复位为 0 才能访问 AFI）
#   ④ AFI 位宽（AFI0_RDCHAN_CTRL/WRCHAN_CTRL 的 bit0 = 32BitEn，1=32 位 0=64 位）：工厂默认 0=64 位，
#      与位流里 64 位 DMA 主设备匹配，不要动它。若位流改用 32 位主设备，需把两寄存器 bit0 置 1
#      （内核 zynq-afi.c/DT xlnx,afi-fpga 同款机制；2026-11-26 曾误置 1 造成 32/64 错配）。
# 用法: xsct -nodisp deploy/pl/pspl_bridge.tcl
if {[catch {connect -url tcp:127.0.0.1:3121} err]} { puts "CONNECT_FAILED: $err"; exit 1 }
if {[catch {targets -set 1} e]} { puts "APU_SELECT_FAILED: $e"; exit 1 }
if {[catch {mwr -force 0xF8000008 0xDF0D} e]} { puts "SLCR_UNLOCK_FAILED: $e"; exit 2 }
# ① FCLK0 门控
if {[catch {set g [mrd -value -force 0xF8000178 1]} gv]} { puts "GATE_READ_FAILED: $gv"; exit 2 }
set g [lindex $g 0]
set gn [expr {$g & 0xFFFFFFFE}]
if {[catch {mwr -force 0xF8000178 $gn} e]} { puts "GATE_WRITE_FAILED: $e"; exit 2 }
# ② 电平移位器：0xF = 全部方向（含 PL→PS）
if {[catch {set l [mrd -value -force 0xF8000900 1]} lv]} { puts "LVL_READ_FAILED: $lv"; exit 2 }
set l [lindex $l 0]
set ln 0xF
if {[catch {mwr -force 0xF8000900 $ln} e]} { puts "LVL_WRITE_FAILED: $e"; exit 2 }
# ③ PL 相关软复位全部清 0
if {[catch {mwr -force 0xF8000240 0x00000000} e]} { puts "RST_CTRL_WRITE_FAILED: $e"; exit 2 }
# 回读验证
set ok 1
if {[catch {set rg [mrd -value -force 0xF8000178 1]} e]} { set rg -1 } else { set rg [lindex $rg 0] }
if {[catch {set rl [mrd -value -force 0xF8000900 1]} e]} { set rl -1 } else { set rl [lindex $rl 0] }
if {[catch {set rr [mrd -value -force 0xF8000240 1]} e]} { set rr -1 } else { set rr [lindex $rr 0] }
if {[catch {set ra [lindex [mrd -value -force 0xF8008000 1] 0]} e]} { set ra -1 }
puts [format "FCLK_GATE(0x178): %s -> %s (rb %s)" $g [format 0x%08X $gn] [format 0x%08X $rg]]
puts [format "LVL_SHFTR(0x900): %s -> 0x%08X (rb %s)" $l [format 0x%08X $ln] [format 0x%08X $rl]]
puts [format "FPGA_RST_CTRL(0x240): -> 0x00000000 (rb %s)" [format 0x%08X $rr]]
puts [format "AFI0_RDCHAN(0x8000) rb %s（bit0=32BitEn，应为 0=64 位）" [format 0x%08X $ra]]
if {$rg == $gn} { puts "FCLK_GATE_OK" } else { set ok 0 }
if {$rl == $ln} { puts "LVL_SHFTR_OK" } else { set ok 0 }
if {$rr == 0} { puts "FPGA_RST_CTRL_OK" } else { set ok 0 }
if {$ok} { puts "PSPL_BRIDGE_OK —— 现在才能访问 PL（烧位流/读写 0x4041xxxx）"; exit 0 }
puts "PSPL_BRIDGE_VERIFY_MISMATCH"
exit 3
