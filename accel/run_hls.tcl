# conv1x1 PoC 的 HLS 构建（v8 块状突发胜者版）。
# 从仓库根跑: vitis_hls -f accel/run_hls.tcl
# 自己定位根目录并把 accel/ 的源码拷进工作区——以前这步是手工的，源码副本会悄悄漂移。
# part 保持 -1：已上板的 v8 位流就是 -1 综合的 RTL，改 -2 会改变 HLS 调度从而破坏 8.25ms 基线复现。
# 新引擎 run_engine.tcl 才统一用 -2。
set root [file normalize [file dirname [info script]]/..]
set work $root/build/hls_conv
file mkdir $work
cd $work
file copy -force $root/accel/conv1x1.cpp $work/conv1x1.cpp
file copy -force $root/accel/tb_conv1x1.cpp $work/tb_conv1x1.cpp

open_project -reset hls_conv_prj
set_top conv1x1
add_files conv1x1.cpp
add_files -tb tb_conv1x1.cpp
open_solution -reset sol1
set_part {xc7z020clg400-1}
create_clock -period 10 -name default
csim_design
csynth_design
cosim_design

# 写 SOLUTION_STAMP：build_conv.tcl 靠它确认 RTL 真是这份源码综合出来的、且综合后没被动过。
proc rtl_sig {dir} {
    set parts {}
    foreach f [lsort [glob -nocomplain -directory $dir *.v]] {
        lappend parts "[file tail $f]:[file size $f]"
    }
    return [join $parts ","]
}
set rtl $work/hls_conv_prj/sol1/syn/verilog
set rpt $work/hls_conv_prj/sol1/syn/report/conv1x1_csynth.rpt
set fh [open $rpt r]; set txt [read $fh]; close $fh
set datestr "?"
regexp {\* Date:[ \t]*([^\r\n]+)} $txt -> datestr
set fh [open $work/SOLUTION_STAMP w]
puts $fh "TOP conv1x1"
puts $fh "SRC_SIZE [file size $root/accel/conv1x1.cpp]"
puts $fh "WORK_SRC_SIZE [file size $work/conv1x1.cpp]"
puts $fh "RTL_SIG [rtl_sig $rtl]"
puts $fh "CSYNTH_DATE $datestr"
close $fh
puts "SOLUTION_STAMP_WRITTEN $work/SOLUTION_STAMP"
close_project
exit