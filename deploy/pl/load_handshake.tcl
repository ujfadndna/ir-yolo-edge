# JTAG 烧录回环位流到 PL（Linux 运行中，走 BSCAN 配置，不影响 PS/系统）
# 用法: xsct deploy/pl/load_handshake.tcl <bit 文件路径>
# 前置: hw_server 已启动（D:\Xilinx\Vitis\2020.2\bin\hw_server.bat）；DAP 健康（deploy/jtag_probe.tcl 验证）
set bit [lindex $argv 0]
if {$bit eq "" || ![file exists $bit]} {
    puts "BIT_NOT_FOUND: $bit"
    exit 1
}
if {[catch {connect -url tcp:127.0.0.1:3121} err]} {
    puts "CONNECT_FAILED: $err"
    exit 1
}
set fid ""
foreach p [targets -target-properties] {
    set nm ""
    catch {set nm [dict get $p name]}
    if {[string match {xc7z020*} $nm]} { set fid [dict get $p target_id] }
}
if {$fid eq ""} {
    puts "NO_FPGA_TARGET（线缆/DAP 异常，先跑 deploy/jtag_probe.tcl）"
    exit 2
}
targets -set $fid
if {[catch {fpga -file $bit} e]} {
    puts "FPGA_LOAD_FAILED: $e"
    exit 3
}
after 1000
puts "FPGA_LOAD_OK $bit"
exit 0
