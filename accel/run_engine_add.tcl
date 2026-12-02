# M4c：add 模式 csim（独立 TB）+ conv 路径 csim/csynth（run_engine.tcl 已含）。本脚本只跑 add TB 的 csim。
set root [file normalize [file dirname [info script]]/..]
set work $root/build/hls_engine_add
file mkdir $work
cd $work
file copy -force $root/accel/conv_engine.cpp $work/conv_engine.cpp
file copy -force $root/accel/pl_requant.h $work/pl_requant.h
file copy -force $root/accel/tb_engine_add.cpp $work/tb_engine_add.cpp
open_project -reset hls_engine_add_prj
set_top conv_engine
add_files conv_engine.cpp
add_files -tb tb_engine_add.cpp
open_solution -reset sol1
set_part {xc7z020clg400-2}
create_clock -period 10 -name default
csim_design
close_project
exit
