# 通用卷积引擎 HLS。从仓库根跑: vitis_hls -f accel/run_engine.tcl
# part 用 -2 与 Vivado 一致。csim 吃 scripts/gen_engine_vectors.py 导出的逐层真实向量。
set root [file normalize [file dirname [info script]]/..]
set work $root/build/hls_engine
file mkdir $work
cd $work
file copy -force $root/accel/conv_engine.cpp $work/conv_engine.cpp
file copy -force $root/accel/pl_requant.h $work/pl_requant.h
file copy -force $root/accel/tb_engine.cpp $work/tb_engine.cpp
open_project -reset hls_engine_prj
set_top conv_engine
add_files conv_engine.cpp
add_files -tb tb_engine.cpp
open_solution -reset sol1
set_part {xc7z020clg400-2}
create_clock -period 10 -name default
# 资源迭代时设 HLS_SKIP_CSIM=1 跳过 csim（63 层约 8 分钟），只跑 csynth 看资源/II
if {[info exists ::env(HLS_SKIP_CSIM)] && $::env(HLS_SKIP_CSIM) == "1"} {
    puts "SKIP_CSIM"
} else {
    csim_design
}
csynth_design
close_project
exit