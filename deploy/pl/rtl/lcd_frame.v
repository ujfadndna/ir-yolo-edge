`timescale 1ns / 1ps
// lcd_frame：DE 模式扫描 + BRAM 帧存读出（ATK-4384 800×480，DE 模式 HS/VS 顶层拉高）
// 帧存：256×192 RGB565，32 位字存储（每字 2 像素，低半字=偶数源列），128 字/行，共 24576 字
// 显示：画面 ×2 最近邻放大居中（512×384 @ 偏移 144,48），窗口外黑色
// 半字选择 = 源列奇偶 = sxw[1]（应用侧 lcd_write_gray 按"偶源列→低半字"打包）
// 流水：调度提前 LEAD=3 拍（地址寄存 1 + BRAM 读出 1 + 输出采样），显示位置与数据严格对齐
module lcd_frame #(
    parameter H_DE_START = 216,
    parameter H_DISP     = 800,
    parameter H_TOTAL    = 1056,
    parameter V_DE_START = 35,
    parameter V_DISP     = 480,
    parameter V_TOTAL    = 525,
    parameter WIN_X0     = 144,
    parameter WIN_Y0     = 48,
    parameter WIN_W      = 512,
    parameter WIN_H      = 384,
    parameter LEAD       = 3,
    parameter H_SYNC     = 96,
    parameter V_SYNC     = 2
)(
    input  wire        pixel_clk,
    input  wire        reset,
    output reg         br_en,
    output reg  [14:0] br_addr,
    input  wire [31:0] br_dout,
    output wire        de_out,
    output wire [7:0]  r_out,
    output wire [7:0]  g_out,
    output wire [7:0]  b_out,
    output wire [10:0] dbg_row,  // 帧内显示行（ILA 数据探针）
    output wire       dbg_trig,  // 首窗口行起点脉冲（py==48 && de 起点；ILA 触发沿）
    output wire       hsync,     // DVI 用：HSYNC 电平（VGA 负极性：脉冲窗内 0）
    output wire       vsync
);
    reg [10:0] hx = 0;
    reg [10:0] vy = 0;
    assign dbg_row = vy - V_DE_START;
    assign dbg_trig = (vy - V_DE_START == 48) && (hx == H_DE_START);
    assign hsync = (hx >= H_SYNC);
    assign vsync = (vy >= V_SYNC);
    always @(posedge pixel_clk) begin
        if (reset) begin
            hx <= 0;
            vy <= 0;
        end else if (hx == H_TOTAL - 1) begin
            hx <= 0;
            vy <= (vy == V_TOTAL - 1) ? 0 : vy + 1;
        end else begin
            hx <= hx + 1;
        end
    end

    // 调度：为 LEAD 拍后的显示位置取数（模 H_TOTAL 回绕，行末 LEAD 拍预排下一行行首）
    wire wrap = (hx + LEAD >= H_TOTAL);
    wire [10:0] vy_s = wrap ? ((vy == V_TOTAL - 1) ? 11'd0 : vy + 1) : vy;
    wire [10:0] sraw = wrap ? (hx + LEAD - H_TOTAL) : (hx + LEAD);
    wire row_de_s = (vy_s >= V_DE_START) && (vy_s < V_DE_START + V_DISP);
    wire s_act = (sraw >= H_DE_START) && (sraw < H_DE_START + H_DISP);
    wire [10:0] px_s = sraw - H_DE_START;        // 调度的行内显示列
    wire [10:0] py_s = vy_s - V_DE_START;        // 调度的帧内显示行
    wire [10:0] sxw = px_s - WIN_X0;             // 窗口列（px_s<WIN_X0 时回绕 → 命中不了 <WIN_W）
    wire [10:0] syw = py_s - WIN_Y0;
    wire sched_de  = row_de_s && s_act;
    wire sched_win = sched_de && (sxw < WIN_W) && (py_s >= WIN_Y0) && (syw < WIN_H);
    wire [14:0] sched_addr = {syw[8:1], sxw[8:2]};  // 源行(8b)×128 + 源列对(7b)
    wire sched_half = sxw[1];                       // 源列奇偶 = (sxw>>1)&1

    // 旗标走 2 级流水；数据走 地址寄存(1)+BRAM(1) —— 采样级对齐
    reg win_d1 = 0, win_d2 = 0, win_d3 = 0;
    reg half_d1 = 0, half_d2 = 0;
    reg de_d1 = 0, de_d2 = 0;
    always @(posedge pixel_clk) begin
        if (reset) begin
            br_en <= 1'b0;
            br_addr <= 15'd0;
            win_d1 <= 0; win_d2 <= 0; win_d3 <= 0;
            half_d1 <= 0; half_d2 <= 0;
            de_d1 <= 0; de_d2 <= 0;
        end else begin
            br_en <= sched_win;
            br_addr <= sched_addr;
            win_d1 <= sched_win;  win_d2 <= win_d1;  win_d3 <= win_d2;
            half_d1 <= sched_half; half_d2 <= half_d1;
            de_d1 <= sched_de;   de_d2 <= de_d1;
        end
    end

    // 采样级：br_dout（描述 S）与 win_d2/half_d2/de_d2（同描述 S）同拍锁存
    reg de_d = 0;
    reg [4:0] r5 = 0;
    reg [5:0] g6 = 0;
    reg [4:0] b5 = 0;
    always @(posedge pixel_clk) begin
        if (reset) begin
            de_d <= 0;
            r5 <= 0; g6 <= 0; b5 <= 0;
        end else begin
            de_d <= de_d2;
            if (win_d2) begin
                if (half_d2) begin
                    r5 <= br_dout[31:27];
                    g6 <= br_dout[26:21];
                    b5 <= br_dout[20:16];
                end else begin
                    r5 <= br_dout[15:11];
                    g6 <= br_dout[10:5];
                    b5 <= br_dout[4:0];
                end
            end
        end
    end

    // RGB565 → RGB888（位复制）；窗口外黑
    assign de_out = de_d;
    assign r_out = (de_d && win_d3) ? {r5, r5[4:2]} : 8'd0;
    assign g_out = (de_d && win_d3) ? {g6, g6[5:4]} : 8'd0;
    assign b_out = (de_d && win_d3) ? {b5, b5[4:2]} : 8'd0;
endmodule
