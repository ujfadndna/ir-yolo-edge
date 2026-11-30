connect -url tcp:127.0.0.1:3121
set fid ""
foreach p [targets -target-properties] {
    set nm ""
    catch {set nm [dict get $p name]}
    if {[string match {xc7z020} $nm]} { set fid [dict get $p target_id] }
}
if {$fid eq ""} { puts "NO_FPGA_TARGET"; exit 2 }
targets -set $fid
if {[catch {fpga -file D:/Yolo-Redlight/build/handshake-vivado/handshake.runs/impl_1/hs_wrapper.bit} e]} { puts "LOAD_FAILED: $e"; exit 3 }
puts "RELOAD_DONE"
exit 0
