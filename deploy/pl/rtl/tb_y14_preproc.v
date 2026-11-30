`timescale 1ns / 1ps
// y14_preproc 测试台（S1）：读测试向量 → 按契约时序送入 s_axis → 收 m_axis → 与期望 .rgb 逐字节比对。
// 由 deploy/pl/sim/run_sim.sh 调用；参数从仿真目录下的 tb_params.txt 读取：
//   <向量目录/> <名称> <lo> <gain> <min> <max>
// 每组向量连跑两帧，帧间按软件的真实做法发一次 frame_rst，验证帧间状态清零。
// 末行 TB_CASE <name> MAXDIFF=<n> STATUS_OK=<0|1> TLAST_OK=<0|1> BYTES=<n>（两帧汇总）
module tb_y14_preproc;
    localparam W_IN = 256, H_IN = 192, N_IN = W_IN * H_IN, OUT_BYTES = 320 * 320 * 3;

    reg aclk = 0, aresetn = 0, frame_rst = 0;
    reg [31:0] ctrl_lo_gain = 0;
    wire [31:0] status_min_max;
    reg [15:0] s_axis_tdata = 0;
    reg s_axis_tvalid = 0;
    wire s_axis_tready;
    wire [31:0] m_axis_tdata;
    wire m_axis_tvalid, m_axis_tlast;
    reg m_axis_tready = 1;

    y14_preproc dut (
        .aclk(aclk), .aresetn(aresetn), .frame_rst(frame_rst), .ctrl_lo_gain(ctrl_lo_gain),
        .status_min_max(status_min_max),
        .s_axis_tdata(s_axis_tdata), .s_axis_tvalid(s_axis_tvalid), .s_axis_tready(s_axis_tready),
        .m_axis_tdata(m_axis_tdata), .m_axis_tvalid(m_axis_tvalid), .m_axis_tready(m_axis_tready),
        .m_axis_tlast(m_axis_tlast));

    always #5 aclk = ~aclk;  // 100 MHz

    // 输出侧反压：每 8 个周期卡住 1 个，检验 valid/ready 握手
    reg [2:0] bp_cnt = 0;
    always @(posedge aclk) begin
        bp_cnt <= bp_cnt + 1;
        m_axis_tready <= (bp_cnt != 3'd4);
    end

    string vec_dir, case_name;
    integer lo, gain, exp_min, exp_max;
    reg [7:0] inbuf [0:N_IN * 2 - 1];
    reg [7:0] expbuf [0:OUT_BYTES - 1];
    integer fi, pf, fo, k, n_bytes, maxdiff, got, expb, d, tl_bad, tl_cnt, status_ok, cyc;
    integer fr, max_all, ok_all, bytes_all;
    string path;
    event frame_go;

    // 调试跟踪：xvlog -d TB_TRACE 时打印模块内部最大值寄存器的每次变化
`ifdef TB_TRACE
    reg [13:0] max_prev = 0;
    always @(posedge aclk) begin
        if (dut.max_reg !== max_prev) begin
            $display("TRACE t=%0t row=%0d x=%0d tdata=%h max_reg=%h", $time, dut.in_row, dut.in_x, s_axis_tdata, dut.max_reg);
            max_prev = dut.max_reg;
        end
    end
`endif

    // 输入驱动：收到 frame_go 后，在 negedge 换数据，tready 在周期中间采样，传输发生在其后的 posedge
    initial begin : drive
        integer accepted;
        forever begin
            @(frame_go);
            accepted = 0;
            @(negedge aclk);
            s_axis_tdata <= {inbuf[1], inbuf[0]};
            s_axis_tvalid <= 1;
            while (accepted < N_IN) begin
                if (s_axis_tready) begin
                    accepted = accepted + 1;
                    @(posedge aclk);
                    #1;
                    if (accepted < N_IN) s_axis_tdata <= {inbuf[2 * accepted + 1], inbuf[2 * accepted]};
                end else begin
                    @(negedge aclk);
                end
            end
            s_axis_tvalid <= 0;
        end
    end

    initial begin
        // 参数经 tb_params.txt 注入：xsim 的 Windows 启动器会把含 "=" 的命令行参数拆开，plusarg 传不进去
        pf = $fopen("tb_params.txt", "r");
        if (pf == 0) begin $display("TB_ERROR cannot open tb_params.txt"); $finish; end
        k = $fscanf(pf, "%s %s %d %d %d %d", vec_dir, case_name, lo, gain, exp_min, exp_max);
        $fclose(pf);
        if (k != 6) begin $display("TB_ERROR bad tb_params.txt fields=%0d", k); $finish; end

        path = $sformatf("%s%s.yuy2", vec_dir, case_name);
        fi = $fopen(path, "rb");
        if (fi == 0) begin $display("TB_ERROR cannot open %s", path); $finish; end
        k = $fread(inbuf, fi);
        $fclose(fi);
        if (k != N_IN * 2) begin $display("TB_ERROR short input %0d", k); $finish; end

        path = $sformatf("%s%s.rgb", vec_dir, case_name);
        fi = $fopen(path, "rb");
        if (fi == 0) begin $display("TB_ERROR cannot open %s", path); $finish; end
        k = $fread(expbuf, fi);
        $fclose(fi);
        if (k != OUT_BYTES) begin $display("TB_ERROR short expected %0d", k); $finish; end
        fo = $fopen("tb_out.rgb", "wb");

        ctrl_lo_gain = {gain[15:0], lo[15:0]};
        aresetn = 0;
        frame_rst = 0;
        repeat (10) @(posedge aclk);
        aresetn = 1;

        max_all = 0;
        ok_all = 1;
        bytes_all = 0;
        for (fr = 0; fr < 2; fr = fr + 1) begin
            frame_rst = 1;
            repeat (3) @(posedge aclk);
            frame_rst = 0;
            -> frame_go;

            n_bytes = 0;
            maxdiff = 0;
            tl_bad = 0;
            tl_cnt = 0;
            cyc = 0;
            while (n_bytes < OUT_BYTES) begin
                @(posedge aclk);
                cyc = cyc + 1;
                if (cyc > 3000000) begin
                    $display("TB_TIMEOUT frame=%0d bytes=%0d maxdiff=%0d", fr, n_bytes, maxdiff);
                    $finish;
                end
                if (m_axis_tvalid === 1'b1 && m_axis_tready === 1'b1) begin
                    for (d = 0; d < 4; d = d + 1) begin
                        got = m_axis_tdata[8 * d +: 8];
                        expb = expbuf[n_bytes + d];
                        k = (got > expb) ? got - expb : expb - got;
                        if (k > maxdiff) maxdiff = k;
                    end
                    if (m_axis_tlast === 1'b1) begin
                        tl_cnt = tl_cnt + 1;
                        if (n_bytes + 4 != OUT_BYTES) tl_bad = 1;
                    end
                    if (fr == 0)  // 第一帧原样落盘，供调试时与期望图逐像素比对
                        $fwrite(fo, "%c%c%c%c", m_axis_tdata[7:0], m_axis_tdata[15:8],
                                m_axis_tdata[23:16], m_axis_tdata[31:24]);
                    n_bytes = n_bytes + 4;
                end
            end
            if (tl_cnt != 1) tl_bad = 1;

            repeat (20) @(posedge aclk);
            status_ok = (status_min_max === {exp_max[15:0], exp_min[15:0]});
            $display("TB_FRAME %0s F=%0d MAXDIFF=%0d STATUS_OK=%0d TLAST_OK=%0d BYTES=%0d STATUS=%h EXP=%h",
                     case_name, fr, maxdiff, status_ok, 1 - tl_bad, n_bytes, status_min_max,
                     {exp_max[15:0], exp_min[15:0]});
            if (maxdiff > max_all) max_all = maxdiff;
            if (status_ok != 1 || tl_bad != 0) ok_all = 0;
            bytes_all = bytes_all + n_bytes;
        end
        $display("TB_CASE %0s MAXDIFF=%0d STATUS_OK=%0d TLAST_OK=%0d BYTES=%0d",
                 case_name, max_all, ok_all, ok_all, bytes_all);
        $fclose(fo);
        $finish;
    end
endmodule
