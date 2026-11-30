`timescale 1ns / 1ps
// y14_preproc — 红外机芯图像预处理（AXI4-Stream）。规格见 docs/preproc-contract.md。
//   输入每拍一个 16bit YUY2 原始样本（Y14 = 值>>2），256×192；输出每拍 4 字节，320×320 RGB，末拍带 TLAST。
//   输入侧三级流水：A 登记接收 → B 减法钳位与整帧统计 → C 乘法并写行缓存（4 个行缓存按行号低两位轮转）。
//   输出侧：先发 40 行补边 → 每内容行等所需两行到齐 → 双线性（横向、纵向各舍入一次）→ 按字节打包 → 再发 40 行补边。
//   源坐标不用除法：s = 0.8·i − 0.1 = (8i − 1)/10，相邻坐标的增量只取决于 i mod 5，用查表加计数实现。
//   帧首拍锁存 lo/gain；frame_rst 同步清掉全部帧内状态；上一帧没发完时不接收新帧。
module y14_preproc #(
    parameter W_IN = 256,
    parameter H_IN = 192,
    parameter W_OUT = 320,
    parameter CONTENT_H = 240,
    parameter PAD_ROWS = 40,
    parameter [7:0] PAD_VALUE = 8'd114
) (
    input  wire        aclk,
    input  wire        aresetn,
    input  wire        frame_rst,
    input  wire [31:0] ctrl_lo_gain,    // [15:0] lo，[31:16] gain（Q8.8）
    output reg  [31:0] status_min_max,  // [15:0] min14，[31:16] max14
    input  wire [15:0] s_axis_tdata,
    input  wire        s_axis_tvalid,
    output wire        s_axis_tready,
    output reg  [31:0] m_axis_tdata,
    output reg         m_axis_tvalid,
    input  wire        m_axis_tready,
    output reg         m_axis_tlast
);
    localparam TOTAL_H = CONTENT_H + 2 * PAD_ROWS;
    localparam ROW_BEATS = W_OUT * 3 / 4;
    localparam LAST_BEAT = ROW_BEATS * TOTAL_H - 1;

    localparam S_IDLE = 4'd0, S_PAD = 4'd1, S_WAIT = 4'd2, S_BEAT = 4'd3,
               S_RA = 4'd4, S_HA = 4'd5, S_VA = 4'd6, S_RB = 4'd7,
               S_HB = 4'd8, S_VB = 4'd9, S_EMIT = 4'd10, S_REL = 4'd11;

    // 源坐标增量表。i0(i+1) − i0(i) 只取决于 i mod 5：i mod 5 = 4 时为 0，其余为 1；
    // i = 0 是钳位结果（真实值 −0.1），它到 i = 1 的增量也为 0，单独处理。
    // 小数权重 Q8 = round(d × 25.6)，d = (8i − 1) mod 10，按 i mod 5 查：{230,179,128,77,26}；i = 0 时权重为 0。
    function [3:0] step1;
        input [2:0] ph;
        begin
            step1 = (ph == 3'd4) ? 4'd0 : 4'd1;
        end
    endfunction

    function [7:0] wq8;
        input [2:0] ph;
        begin
            case (ph)
                3'd0: wq8 = 8'd230;
                3'd1: wq8 = 8'd179;
                3'd2: wq8 = 8'd128;
                3'd3: wq8 = 8'd77;
                default: wq8 = 8'd26;
            endcase
        end
    endfunction

    function [2:0] phinc;
        input [2:0] ph;
        begin
            phinc = (ph == 3'd4) ? 3'd0 : (ph + 3'd1);
        end
    endfunction

    // 4 个行缓存按行号低两位轮转；输入侧置位，输出侧在一行不再被需要时清除
    reg [7:0] bank0 [0:W_IN - 1];
    reg [7:0] bank1 [0:W_IN - 1];
    reg [7:0] bank2 [0:W_IN - 1];
    reg [7:0] bank3 [0:W_IN - 1];
    reg [3:0] row_valid;
    reg [3:0] row_set;
    reg [3:0] row_clr;

    function [7:0] bankrd;
        input [1:0] b;
        input [8:0] a;
        begin
            case (b)
                2'd0: bankrd = bank0[a];
                2'd1: bankrd = bank1[a];
                2'd2: bankrd = bank2[a];
                default: bankrd = bank3[a];
            endcase
        end
    endfunction

    // ---------------- 输出侧状态（先声明，输入侧的 tready 要用 ostate） ----------------
    reg [3:0] ostate;
    reg [8:0] out_row, beat_j, cur_x, xa, xb;
    reg [16:0] beat_cnt;
    reg [1:0] bankA, bankB, pat;
    reg [7:0] wy_r, wx_r, r00, r01, r10, r11, hA, hB, pA, pB;
    reg [8:0] x0r;   // cur_x 对应的源列（整数部分）
    reg [7:0] wxr;   // cur_x 对应的横向权重
    reg [2:0] xph;   // cur_x mod 5
    reg [8:0] ry0;   // 当前内容行的源行
    reg [7:0] rwy;   // 当前内容行的纵向权重
    reg [2:0] rph;   // 当前内容行 mod 5

    // ---------------- 输入侧 ----------------
    reg        in_active;
    reg [8:0]  in_row, in_x;
    reg        go_q, first_q;      // A 级输出：上一拍接收的样本
    reg [13:0] y14_q;
    reg [8:0]  x_q, row_q;
    reg        go2;                // B 级输出
    reg [13:0] v14_q;
    reg [8:0]  x2, row2;
    reg [15:0] lo_reg, gain_reg;
    reg [13:0] min_reg, max_reg;

    wire [1:0] in_bank  = in_row[1:0];
    wire       out_idle = (ostate == S_IDLE);
    // 帧进行中：目标行缓存空闲即可收；不在帧中（新帧首拍）：要求上一帧已全部发完
    assign     s_axis_tready = in_active ? !row_valid[in_bank] : out_idle;
    wire       in_go    = s_axis_tvalid && s_axis_tready;
    wire       in_start = in_go && !in_active;
    wire [13:0] y14     = s_axis_tdata[15:2];

    // B 级：帧首拍直接用 ctrl 线上的新窗口；统计从全量程初值出发
    wire [15:0] lo_now   = first_q ? ctrl_lo_gain[15:0] : lo_reg;
    wire [15:0] gain_now = first_q ? ctrl_lo_gain[31:16] : gain_reg;
    wire [13:0] mn_now   = first_q ? 14'h3FFF : min_reg;
    wire [13:0] mx_now   = first_q ? 14'd0 : max_reg;
    wire [13:0] v_nxt    = (y14_q >= lo_now) ? (y14_q - lo_now) : 14'd0;
    // C 级：映射 p = ((Y14 − lo) × gain) >> 8，钳位到 255
    wire [29:0] prod     = v14_q * gain_reg;
    wire [7:0]  pm       = |prod[29:16] ? 8'd255 : prod[15:8];

    always @(posedge aclk) begin
        if (!aresetn || frame_rst) begin
            in_active <= 1'b0;
            in_row <= 9'd0;
            in_x <= 9'd0;
            go_q <= 1'b0;
            first_q <= 1'b0;
            go2 <= 1'b0;
            lo_reg <= 16'd0;
            gain_reg <= 16'd0;
            min_reg <= 14'h3FFF;
            max_reg <= 14'd0;
            status_min_max <= 32'd0;
            row_set <= 4'b0;
        end else begin
            row_set <= 4'b0;
            // A：握手登记。样本本体下一拍再处理
            go_q <= in_go;
            first_q <= in_start;
            y14_q <= y14;
            x_q <= in_x;
            row_q <= in_row;
            if (in_go) begin
                in_active <= 1'b1;
                if (in_x == W_IN - 1) begin
                    in_x <= 9'd0;
                    if (in_row == H_IN - 1) begin
                        in_active <= 1'b0;
                        in_row <= 9'd0;
                    end else begin
                        in_row <= in_row + 9'd1;
                    end
                end else begin
                    in_x <= in_x + 9'd1;
                end
            end
            // B：减法钳位、锁存窗口、更新整帧统计
            go2 <= go_q;
            v14_q <= v_nxt;
            x2 <= x_q;
            row2 <= row_q;
            if (go_q) begin
                lo_reg <= lo_now;
                gain_reg <= gain_now;
                if (y14_q < mn_now) min_reg <= y14_q;
                if (y14_q > mx_now) max_reg <= y14_q;
            end
            // C：乘法并写行缓存；一行写完置 valid，整帧写完更新 status
            if (go2) begin
                case (row2[1:0])
                    2'd0: bank0[x2] <= pm;
                    2'd1: bank1[x2] <= pm;
                    2'd2: bank2[x2] <= pm;
                    default: bank3[x2] <= pm;
                endcase
                if (x2 == W_IN - 1) begin
                    row_set[row2[1:0]] <= 1'b1;
                    if (row2 == H_IN - 1) status_min_max <= {2'b00, max_reg, 2'b00, min_reg};
                end
            end
        end
    end

    always @(posedge aclk) begin
        if (!aresetn || frame_rst) row_valid <= 4'b0;
        else row_valid <= (row_valid | row_set) & ~row_clr;
    end

    // ---------------- 输出侧 ----------------
    wire [8:0] xa_n      = (4 * beat_j) / 3;          // 本拍涉及的两个像素
    wire [8:0] xb_n      = (4 * beat_j + 3) / 3;
    wire       xa_first  = (beat_j == 9'd0);
    wire [1:0] dxa       = xa_n - cur_x;              // 0 或 1：上一拍的第二像素可能就是本拍的第一像素
    wire [8:0] ry1       = (ry0 + 9'd1 > H_IN - 1) ? (H_IN - 1) : (ry0 + 9'd1);
    wire [2:0] rph1      = phinc(rph);
    wire       row_last  = (out_row == PAD_ROWS + CONTENT_H - 1);
    wire       row_first = (out_row == PAD_ROWS);
    wire       row_release = row_last || (!row_first && (step1(rph) == 4'd1));  // 下一内容行不再需要源行 ry0
    wire [8:0] nrow      = out_row + 9'd1;
    wire       nrow_pad  = (nrow < PAD_ROWS) || (nrow >= PAD_ROWS + CONTENT_H);
    wire       rows_ready = row_valid[ry0[1:0]] && ((ry1[1:0] == ry0[1:0]) || row_valid[ry1[1:0]]);

    // cur_x 前进一步、两步后的源坐标（cur_x 的三个寄存器 x0r / wxr / xph 同步维护）
    wire [2:0] xph1 = phinc(xph);
    wire [8:0] x0_1 = (cur_x == 9'd0) ? x0r : (x0r + step1(xph));  // 前进一步后的源列

    wire [8:0] cur_x1 = (x0r + 9'd1 > W_IN - 1) ? (W_IN - 1) : (x0r + 9'd1);
    wire [7:0] rd_a0  = bankrd(bankA, x0r);
    wire [7:0] rd_a1  = bankrd(bankA, cur_x1);
    wire [7:0] rd_b0  = bankrd(bankB, x0r);
    wire [7:0] rd_b1  = bankrd(bankB, cur_x1);
    // 横向、纵向各舍入一次：(a·(256 − w) + b·w + 128) >> 8
    wire [7:0] hA_nxt = ((r00 * (256 - wx_r)) + (r01 * wx_r) + 128) >> 8;
    wire [7:0] hB_nxt = ((r10 * (256 - wx_r)) + (r11 * wx_r) + 128) >> 8;
    wire [7:0] pv     = ((hA * (256 - wy_r)) + (hB * wy_r) + 128) >> 8;

    always @(posedge aclk) begin
        if (!aresetn || frame_rst) begin
            ostate <= S_IDLE;
            out_row <= 9'd0;
            beat_j <= 9'd0;
            beat_cnt <= 17'd0;
            m_axis_tvalid <= 1'b0;
            m_axis_tlast <= 1'b0;
            m_axis_tdata <= 32'd0;
            row_clr <= 4'b0;
            cur_x <= 9'd0;
            x0r <= 9'd0;
            wxr <= 8'd0;
            xph <= 3'd0;
            ry0 <= 9'd0;
            rwy <= 8'd0;
            rph <= 3'd0;
        end else begin
            row_clr <= 4'b0;
            case (ostate)
                S_IDLE: begin
                    if (in_start) begin          // 帧首拍到达才开始发补边行；行坐标从 0 起算
                        out_row <= 9'd0;
                        beat_j <= 9'd0;
                        beat_cnt <= 17'd0;
                        ry0 <= 9'd0;
                        rwy <= 8'd0;
                        rph <= 3'd0;
                        ostate <= S_PAD;
                    end
                end
                S_PAD: begin
                    if (!m_axis_tvalid) begin
                        m_axis_tdata <= {PAD_VALUE, PAD_VALUE, PAD_VALUE, PAD_VALUE};
                        m_axis_tvalid <= 1'b1;
                        m_axis_tlast <= (beat_cnt == LAST_BEAT);
                    end else if (m_axis_tready) begin
                        m_axis_tvalid <= 1'b0;
                        beat_cnt <= beat_cnt + 1'b1;
                        if (beat_j == ROW_BEATS - 1) begin
                            beat_j <= 9'd0;
                            out_row <= nrow;
                            ostate <= (nrow == TOTAL_H) ? S_IDLE : (nrow_pad ? S_PAD : S_WAIT);
                        end else begin
                            beat_j <= beat_j + 1'b1;
                        end
                    end
                end
                S_WAIT: begin
                    if (rows_ready) begin
                        bankA <= ry0[1:0];
                        bankB <= ry1[1:0];
                        wy_r <= rwy;
                        ostate <= S_BEAT;
                    end
                end
                S_BEAT: begin
                    xa <= xa_n;
                    xb <= xb_n;
                    pat <= (beat_j % 3);
                    if (xa_first) begin
                        cur_x <= 9'd0;             // 行首：源坐标 (0, 权重 0)
                        x0r <= 9'd0;
                        wxr <= 8'd0;
                        xph <= 3'd0;
                    end else if (dxa == 2'd1) begin
                        cur_x <= xa_n;
                        x0r <= x0_1;
                        wxr <= wq8(xph1);
                        xph <= xph1;
                    end else begin
                        cur_x <= xa_n;             // dxa = 0：与本拍之前的像素相同
                    end
                    ostate <= S_RA;
                end
                S_RA: begin
                    r00 <= rd_a0;
                    r01 <= rd_a1;
                    r10 <= rd_b0;
                    r11 <= rd_b1;
                    wx_r <= wxr;
                    ostate <= S_HA;
                end
                S_HA: begin
                    hA <= hA_nxt;
                    hB <= hB_nxt;
                    ostate <= S_VA;
                end
                S_VA: begin
                    pA <= pv;
                    if (xb == xa) begin
                        pB <= pv;
                        ostate <= S_EMIT;
                    end else begin                 // 前进到本拍的第二个像素（恒为一步）
                        cur_x <= xb;
                        x0r <= x0_1;
                        wxr <= wq8(xph1);
                        xph <= xph1;
                        ostate <= S_RB;
                    end
                end
                S_RB: begin
                    r00 <= rd_a0;
                    r01 <= rd_a1;
                    r10 <= rd_b0;
                    r11 <= rd_b1;
                    wx_r <= wxr;
                    ostate <= S_HB;
                end
                S_HB: begin
                    hA <= hA_nxt;
                    hB <= hB_nxt;
                    ostate <= S_VB;
                end
                S_VB: begin
                    pB <= pv;
                    ostate <= S_EMIT;
                end
                S_EMIT: begin
                    if (!m_axis_tvalid) begin
                        m_axis_tvalid <= 1'b1;
                        m_axis_tlast <= (beat_cnt == LAST_BEAT);
                        case (pat)
                            2'd0: m_axis_tdata <= {pB, pA, pA, pA};
                            2'd1: m_axis_tdata <= {pB, pB, pA, pA};
                            default: m_axis_tdata <= {pB, pB, pB, pA};
                        endcase
                    end else if (m_axis_tready) begin
                        m_axis_tvalid <= 1'b0;
                        beat_cnt <= beat_cnt + 1'b1;
                        if (beat_j == ROW_BEATS - 1) begin
                            ostate <= S_REL;
                        end else begin
                            beat_j <= beat_j + 1'b1;
                            ostate <= S_BEAT;
                        end
                    end
                end
                S_REL: begin
                    if (row_release) row_clr[bankA] <= 1'b1;
                    if (!row_last) begin           // 源行前进一步（行 0 是钳位结果，到行 1 不增），权重按新的相位查
                        ry0 <= row_first ? ry0 : (ry0 + step1(rph));
                        rwy <= wq8(rph1);
                        rph <= rph1;
                    end
                    out_row <= nrow;
                    beat_j <= 9'd0;
                    ostate <= nrow_pad ? S_PAD : S_WAIT;
                end
                default: ostate <= S_IDLE;
            endcase
        end
    end
endmodule
