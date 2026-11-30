# 经 DAP 使能 FCLK0 —— FCLK 的门控位在 0xF8000178 bit0（SET_TO_DISABLE：写 0 = 使能），
# 这才是内核 clkc 驱动使用的门（drivers/clk/zynq/clkc.c: fclk_gate_reg = 0x170+8）；
# 0xF8000170 只含 mux[5:4]/div0[13:8](ONE_BASED)/div1[25:20]，没有门控位（此前写它无效）。
# 必须在任何 PL 访问之前执行；在 clk_disable_unused（boot+约14s）之后执行则本次会话内永久有效。
# 用法: xsct deploy/pl/enable_fclk0.tcl
if {[catch {connect -url tcp:127.0.0.1:3121} err]} { puts "CONNECT_FAILED: $err"; exit 1 }
if {[catch {targets -set 1} e]} { puts "APU_SELECT_FAILED: $e"; exit 1 }
if {[catch {mwr -force 0xF8000008 0xDF0D} e]} { puts "SLCR_UNLOCK_FAILED: $e"; exit 2 }
if {[catch {set g [mrd -value -force 0xF8000178 1]} gv]} { puts "GATE_READ_FAILED: $gv"; exit 2 }
set g [lindex $g 0]
set new [expr {$g & 0xFFFFFFFE}]
if {[catch {mwr -force 0xF8000178 $new} e]} { puts "GATE_WRITE_FAILED: $e"; exit 2 }
if {[catch {set rb [mrd -value -force 0xF8000178 1]} rv]} { puts "GATE_VERIFY_READ_FAILED: $rv"; exit 2 }
set rb [lindex $rb 0]
if {[catch {set dv [mrd -value -force 0xF8000170 1]} dvv]} { set div "?" } else { set div [lindex $dvv 0] }
puts [format "FPGA0_GATE(0x178): %s -> %s (readback %s)  CLK_CTRL(0x170)=%s" $g [format 0x%08X $new] [format 0x%08X $rb] $div]
if {$rb == $new} {
    puts "FCLK0_ENABLED_OK (gate=0)"
    exit 0
}
puts "FCLK0_VERIFY_MISMATCH"
exit 3
