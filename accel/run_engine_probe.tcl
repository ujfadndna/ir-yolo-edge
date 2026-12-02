# Task5b 判别探针：对现存 sol1（run15）RTL 直接 cosim，不重新 csynth，引擎源码零改动。
# 用法（仓库根）: PROBE_LO=<lo> PROBE_HI=<hi> vitis_hls.bat -f accel/run_engine_probe.tcl
#   例: PROBE_LO=63 PROBE_HI=63 → 只跑 L63 一次顶层调用，cosim 报告延迟即该层周期。
# 层区间走环境变量：本机 vitis_hls.bat 2020.2 的 -tclargs 未按 UG1399 把参数放进 $argc/$argv
# （实测 $argv 吞进 "-f <script>"，TB 收到 lo=0 跑了 L0），环境变量继承可靠，不再依赖 -tclargs。
# TB 交换方式：build/hls_engine/tb_engine.cpp 是 run_engine.tcl 用 file copy 生成的
# build 树副本（不是仓库源码）——备份它、用 accel/tb_engine_probe.cpp 覆盖、cosim 后还原。
# 工程与 sol1 元数据（open_project 不带 -reset / open_solution 不带 -reset）与 sol1/syn
# RTL 全程不动；cosim 前置检查 syn/verilog 存在（hls-run-flow 纪律）。
set lo  [lindex $argv 0]
set hi  [lindex $argv 1]
if {[info exists ::env(PROBE_LO)]} { set lo $::env(PROBE_LO) }
if {[info exists ::env(PROBE_HI)]} { set hi $::env(PROBE_HI) }
if {![string is integer -strict $lo] || ![string is integer -strict $hi]} {
    puts "USAGE: PROBE_LO=<lo> PROBE_HI=<hi> vitis_hls.bat -f accel/run_engine_probe.tcl"
    exit 1
}
set root [file normalize [file dirname [info script]]/..]
set work $root/build/hls_engine
cd $work
# 0) cosim 前置检查：csynth 产物必须在
if {![file isdirectory [file join $work hls_engine_prj sol1 syn verilog]]} {
    puts "PROBE_ABORT sol1/syn/verilog missing - csynth artifact required before cosim"
    exit 1
}
puts "PROBE_START lo=$lo hi=$hi work=$work"
# 1) 换 TB（备份 → 覆盖 build 树副本）
file copy -force [file join $work tb_engine.cpp] [file join $work tb_engine.cpp.probebak]
file copy -force [file join $root accel tb_engine_probe.cpp] [file join $work tb_engine.cpp]
set rc 1
if {[catch {
    open_project hls_engine_prj
    open_solution sol1
    # 2020.2 原生命令；-trace_level none 免波形加速；-argv 把层区间传给 TB main；
    # PROBE_SETUP=1 时只生成仿真文件不启动 xsim（用于非驻留层：先补丁 gmem0 数组深度
    # （cosim 按 bundle 拼接 depth 和分配、小于非驻留层 in 实际跨度，见 task-5b 报告），
    # 再手动 xelab/xsim 从 autotb 进度时间戳取 RTL latency；仅改生成文件，不动 RTL 源。
    set setupflag ""
    if {[info exists ::env(PROBE_SETUP)] && $::env(PROBE_SETUP) == "1"} { set setupflag "-setup" }
    cosim_design -rtl verilog -trace_level none -argv "$lo $hi" $setupflag
    set rc 0
} emsg]} {
    puts "PROBE_COSIM_ERROR: $emsg"
}
# 2) 无论成败还原 build 树 TB 副本
file copy -force [file join $work tb_engine.cpp.probebak] [file join $work tb_engine.cpp]
file delete -force [file join $work tb_engine.cpp.probebak]
if {$rc == 0} {
    puts "PROBE_DONE lo=$lo hi=$hi"
} else {
    puts "PROBE_FAILED lo=$lo hi=$hi"
    exit 1
}
exit
