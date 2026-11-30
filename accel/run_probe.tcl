# 硬件探针 HLS：一个工程两个 solution（带宽探针 + 64 路 MAC 骨架），省一次构建。
# 从仓库根跑: vitis_hls -f accel/run_probe.tcl
# part 用 -2，与 Vivado 一致（PoC 的 run_hls.tcl 保留 -1 是为了复现已上板的 v8 基线）。
set root [file normalize [file dirname [info script]]/..]
set work $root/build/hls_probe
file mkdir $work
cd $work
file copy -force $root/accel/bw_probe.cpp $work/bw_probe.cpp
file copy -force $root/accel/mac64.cpp $work/mac64.cpp
open_project -reset hls_probe_prj
add_files bw_probe.cpp
add_files mac64.cpp
open_solution -reset sol_bw
set_part {xc7z020clg400-2}
create_clock -period 10 -name default
set_top bw_probe
csynth_design
open_solution -reset sol_mac
set_part {xc7z020clg400-2}
create_clock -period 10 -name default
set_top mac64
csynth_design
close_project
exit