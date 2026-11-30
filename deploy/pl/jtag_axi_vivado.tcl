# 诊断：用 JTAG-to-AXI 主设备（build_dma_debug.tcl 产物）以不同的缓存 / 保护属性读 DDR，
# 判断 HP 口是否因访问属性（ARCACHE / ARPROT）而拒绝（DECERR）。读不到有效数据时调试核返回 dec0de1c 占位值。
# 前置：已载入 dmadbg_wrapper.bit；已执行 pspl_bridge.tcl（LVL_SHFTR_EN = 0x1F）；hw_server 在 3121 端口。
# 用法: vivado -mode batch -source deploy/pl/jtag_axi_vivado.tcl -nolog -nojournal
open_hw_manager
connect_hw_server -url localhost:3121
open_hw_target
set dev [lindex [get_hw_devices xc7z020*] 0]
current_hw_device $dev
refresh_hw_device $dev
set axis [get_hw_axis]
if {[llength $axis] == 0} { puts "NO_HW_AXIS"; exit 2 }
set ax [lindex $axis 0]
puts "HW_AXIS $ax"

proc txn {name type addr len opts} {
    global ax
    set cmd [list create_hw_axi_txn $name -type $type -address [format 0x%08X $addr] -len $len]
    foreach o $opts { lappend cmd {*}$o }
    lappend cmd $ax
    if {[catch {eval $cmd} err]} { puts "CREATE_FAIL $name $err"; return }
    if {[catch {run_hw_axi $name} err]} { puts "RUN_ERR $name $err" } else { puts "RUN_OK $name $type [format 0x%08X $addr] $opts" }
    if {$type eq "read"} {
        if {[catch {set v [get_property DATA [get_hw_axi_txns $name]]} err]} { puts "  data(<error>) $err" } else { puts "  data=$v" }
    }
    catch {delete_hw_axi_txn $name}
}

# 期望读到的真实数据（小端 64 位）：0x2266ABEF3377BB00
txn c_default read 0x3F000000 1 {}
txn c_cache0 read 0x3F000000 1 [list -cache 0]
txn c_cache3 read 0x3F000000 1 [list -cache 3]
txn c_cache15 read 0x3F000000 1 [list -cache 15]
txn c_cache15_prot0 read 0x3F000000 1 [list -cache 15 -prot 0]
txn c_cache3_prot0 read 0x3F000000 1 [list -cache 3 -prot 0]
txn c_prot2 read 0x3F000000 1 [list -cache 15 -prot 2]
txn c_id1 read 0x3F000000 1 [list -cache 15 -id 1]
puts "JTAG_AXI_CACHE_TEST_DONE"
close_hw_target
disconnect_hw_server
exit
