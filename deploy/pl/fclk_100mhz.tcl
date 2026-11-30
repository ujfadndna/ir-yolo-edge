# 把 FCLK0 固定为 100 MHz（IO PLL 1000 MHz ÷ 10）。预处理位流只在 100 MHz 下时序收敛（WNS +0.407 ns）。
# 板上实测寄存器原值为 0x00200500（÷5 = 200 MHz），没有可用的 fclk sysfs 入口，只能经 DAP 写。
# 时钟门控是「置 1 关」：改分频前先关门控，改完读回；保留其余位不动。
# 随后仍需执行 pspl_bridge.tcl（重新打开门控并使能电平移位器）。
# 用法: xsct -nodisp deploy/pl/fclk_100mhz.tcl
if {[catch {connect -url tcp:127.0.0.1:3121} err]} { puts "CONNECT_FAILED: $err"; exit 1 }
set fid ""
foreach p [targets -target-properties] {
    set nm ""
    catch {set nm [dict get $p name]}
    if {[string match {APU*} $nm]} { set fid [dict get $p target_id] }
}
if {$fid eq ""} { puts "NO_APU"; exit 2 }
targets -set $fid
if {[catch {mwr -force 0xF8000008 0xDF0D} e]} { puts "SLCR_UNLOCK_FAILED: $e"; exit 2 }
if {[catch {set g [lindex [mrd -value -force 0xF8000178 1] 0]} gv]} { puts "GATE_READ_FAILED: $gv"; exit 2 }
# 关门控（置 1 = 关）。Tcl 的行尾 # 不是注释，注释必须单独成行
mwr -force 0xF8000178 [expr {$g | 0x1}]
set c [lindex [mrd -value -force 0xF8000170 1] 0]
# DIVISOR0 = 10 → 100 MHz，其余位保持
set n [expr {($c & 0xFFFFC03F) | 0x00000A00}]
mwr -force 0xF8000170 $n
set rb [lindex [mrd -value -force 0xF8000170 1] 0]
puts [format "FCLK0_CTRL(0x170): 0x%08X -> 0x%08X (rb 0x%08X), gate(0x178) now 0x%08X" $c $n $rb [lindex [mrd -value -force 0xF8000178 1] 0]]
if {$rb == $n} { puts "FCLK0_100MHZ_OK" } else { puts "FCLK0_SET_MISMATCH"; exit 3 }
exit 0
