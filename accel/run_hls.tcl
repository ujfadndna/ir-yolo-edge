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
close_project
exit