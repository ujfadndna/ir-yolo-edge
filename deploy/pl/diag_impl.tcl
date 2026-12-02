# 实现后诊断（AMD 官方排障链，12-02）：AR 66314 拥塞 / AR 1033308 RQS / 高扇出 / 分层资源 / 保持违例
# 用法（MCP 会话内）: 先 open_checkpoint 一个 placed/routed dcp，再
#       set ::env(DIAG_TAG) E_postplace ; source deploy/pl/diag_impl.tcl
# 输出: build/instrument/diag_<tag>_*.rpt
# 注意：RQS 的 -file 写文本报告；要自动回灌用 write_qor_suggestions -file x.rqs 再 read_qor_suggestions。
set tag [expr {[info exists ::env(DIAG_TAG)] ? $env(DIAG_TAG) : "design"}]
set out build/instrument
file mkdir $out
puts "DIAG_BEGIN tag=$tag maxThreads=[get_param general.maxThreads]"
report_qor_suggestions -file $out/diag_${tag}_rqs.rpt
report_design_analysis -congestion -complexity -file $out/diag_${tag}_congestion.rpt
report_utilization -hierarchical -hierarchical_depth 4 -file $out/diag_${tag}_hier_util.rpt
report_high_fanout_nets -fanout_greater_than 300 -max_nets 30 -load_types -file $out/diag_${tag}_highfanout.rpt
report_timing -delay_type min -max_paths 8 -file $out/diag_${tag}_hold.rpt
puts "DIAG_DONE $tag"
