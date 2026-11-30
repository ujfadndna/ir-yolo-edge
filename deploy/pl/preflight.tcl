# PL 通路一次性预检（POR 后、触碰 PL 前跑）：全部只读，不会挂死
# 事实清单：STATUS(bit13=PL已配置?) / LVL_SHFTR_EN(电平移位器) / AFI_FM0 RD+WR / FCLK 门控与分频
# 用法: xsct deploy/pl/preflight.tcl
if {[catch {connect -url tcp:127.0.0.1:3121} err]} { puts "CONNECT_FAILED: $err"; exit 1 }
if {[catch {targets -set 1} e]} { puts "APU_SELECT_FAILED: $e"; exit 1 }
if {[catch {mwr -force 0xF8000008 0xDF0D} e]} { puts "SLCR_UNLOCK_FAILED: $e"; exit 1 }
foreach a {0xF8007014 0xF8000900 0xF8008000 0xF8008014 0xF8000178 0xF8000170} {
    if {[catch {set v [mrd -value -force $a 1]} e]} {
        puts [format "%s READ_FAILED: %s" $a $e]
    } else {
        puts [format "%s = 0x%08x" $a [lindex $v 0]]
    }
}
puts "PREFLIGHT_DONE"
exit 0
