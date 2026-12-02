# M2a 双乘原型：sol_exh(K=16 穷举 csim) / sol1(K=1152 随机 csim + csynth@5ns) / sol_scalar(对照 csynth@5ns)
set root [file normalize [file dirname [info script]]/..]
set work $root/build/hls_macpack
file mkdir $work
cd $work
file copy -force $root/accel/mac_pack_proto.cpp $work/mac_pack_proto.cpp
open_project -reset hls_macpack_prj
open_solution -reset sol_exh
set_part {xc7z020clg400-2}
create_clock -period 5 -name default
set_top mac_pack
add_files mac_pack_proto.cpp -cflags "-DK_LEN=16"
add_files -tb mac_pack_proto.cpp -cflags "-DK_LEN=16"
open_solution -reset sol1
set_part {xc7z020clg400-2}
create_clock -period 5 -name default
set_top mac_pack
add_files mac_pack_proto.cpp -cflags "-DK_LEN=1152"
add_files -tb mac_pack_proto.cpp -cflags "-DK_LEN=1152"
csynth_design
open_solution -reset sol_scalar
set_part {xc7z020clg400-2}
create_clock -period 5 -name default
set_top mac_scalar
add_files mac_pack_proto.cpp -cflags "-DK_LEN=1152"
csynth_design
close_project
exit
